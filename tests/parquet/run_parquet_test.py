#!/usr/bin/env python3
# Souffle - A Datalog Compiler
# Copyright (c) 2026 The Souffle Developers. All rights reserved
# Licensed under the Universal Permissive License v 1.0 as shown at:
# - https://opensource.org/licenses/UPL
# - <souffle root>/licenses/SOUFFLE-UPL.txt

"""Integration tests for the Parquet IO type (IO=parquet).

Each case runs Soufflé (interpreted, or compiled with -c) one or more times and
compares CSV outputs. Usage:

  run_parquet_test.py --souffle BIN --mode {interpreted,compiled} --case CASE
                      --src TESTS_PARQUET_DIR --work WORK_DIR [--evaluation DIR]
"""

import argparse
import os
import pathlib
import re
import shutil
import subprocess
import sys


class TestFailure(Exception):
    pass


def run_souffle(args, program, workdir, extra=(), expect_ok=True, expect_error=None):
    cmd = [args.souffle]
    if args.mode == "compiled":
        cmd.append("-c")
    if args.wide:
        cmd.extend(["-M", "WIDE=1"])
    cmd.extend(extra)
    cmd.append(str(program))
    proc = subprocess.run(cmd, cwd=workdir, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          errors="replace")
    output = proc.stdout + proc.stderr
    if expect_ok and proc.returncode != 0:
        raise TestFailure("souffle failed ({}):\n{}\n{}".format(proc.returncode, " ".join(cmd), output))
    if not expect_ok:
        if proc.returncode == 0:
            raise TestFailure("souffle unexpectedly succeeded:\n{}\n{}".format(" ".join(cmd), output))
        if expect_error and expect_error not in output:
            raise TestFailure("expected error containing {!r}, got:\n{}".format(expect_error, output))
    return output


def sorted_lines(path):
    with open(path, "rb") as f:
        return sorted(f.read().split(b"\n"))


def compare_csv(expected_dir, actual_dir, names):
    for name in names:
        exp = pathlib.Path(expected_dir) / (name + ".csv")
        act = pathlib.Path(actual_dir) / (name + ".csv")
        if not act.exists():
            raise TestFailure("missing output {}".format(act))
        if sorted_lines(exp) != sorted_lines(act):
            raise TestFailure("outputs differ: {} vs {}".format(exp, act))


def fresh_dir(path):
    path = pathlib.Path(path)
    if path.exists():
        shutil.rmtree(path)
    path.mkdir(parents=True)
    return path


def instantiate(src, dst, **subst):
    text = pathlib.Path(src).read_text(encoding="utf-8")
    for key, value in subst.items():
        text = text.replace("@{}@".format(key), str(value))
    pathlib.Path(dst).write_text(text, encoding="utf-8")


def is_wide(souffle):
    out = subprocess.run([souffle, "--version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True).stdout
    return "Word size: 64 bits" in out


ROUNDTRIP_RELATIONS = ["Num", "Uns", "Flt", "Sym", "Mixed", "Sub", "Empty", "NullTrue", "NullFalse"]


def case_roundtrip(args, work, compression, row_group_size):
    """Write all primitive types with Soufflé, read them back, compare with direct CSV output."""
    shutil.copy(pathlib.Path(args.src) / "types.dl", work / "types.dl")
    instantiate(pathlib.Path(args.src) / "roundtrip_write.dl", work / "write.dl",
                COMPRESSION=compression, ROW_GROUP_SIZE=row_group_size)
    shutil.copy(pathlib.Path(args.src) / "roundtrip_read.dl", work / "read.dl")
    out1 = fresh_dir(work / "written")
    out2 = fresh_dir(work / "read")
    run_souffle(args, work / "write.dl", work, ["-D", str(out1)])
    for name in ROUNDTRIP_RELATIONS:
        if not (out1 / (name + ".parquet")).exists():
            raise TestFailure("missing {}.parquet".format(name))
    run_souffle(args, work / "read.dl", work, ["-F", str(out1), "-D", str(out2)])
    compare_csv(out1, out2, ROUNDTRIP_RELATIONS)
    # sanity: the nullary relations really differ
    if (out2 / "NullTrue.csv").stat().st_size == 0:
        raise TestFailure("NullTrue should be non-empty")
    if (out2 / "NullFalse.csv").stat().st_size != 0:
        raise TestFailure("NullFalse should be empty")
    if (out2 / "Empty.csv").stat().st_size != 0:
        raise TestFailure("Empty should be empty")


def case_large(args, work, compression):
    """1,000,000-tuple round trip."""
    instantiate(pathlib.Path(args.src) / "large_write.dl", work / "write.dl", COMPRESSION=compression)
    shutil.copy(pathlib.Path(args.src) / "large_read.dl", work / "read.dl")
    out1 = fresh_dir(work / "written")
    out2 = fresh_dir(work / "read")
    run_souffle(args, work / "write.dl", work, ["-D", str(out1)])
    out = run_souffle(args, work / "read.dl", work, ["-F", str(out1), "-D", str(out2)])
    if "Big\t1000000" not in out:
        raise TestFailure("expected 1000000 tuples, got:\n" + out)
    compare_csv(out1, out2, ["Big"])


INPUT_RE = re.compile(r"^(\s*)\.input\s+([A-Za-z_?][\w.?]*)\s*(\([^)]*\))?\s*$")


def case_csv_equivalence(args, work, test_name):
    """Run an evaluation test with its CSV facts and with the same facts in Parquet; outputs must match."""
    test_dir = pathlib.Path(args.evaluation) / test_name
    program = (test_dir / (test_name + ".dl")).read_text(encoding="utf-8")
    lines = program.split("\n")
    inputs = []
    for line in lines:
        m = INPUT_RE.match(line)
        if m:
            inputs.append(m.group(2))
    if not inputs:
        raise TestFailure("no .input directives found in " + test_name)

    # 1. Convert the CSV facts to Parquet by outputting each input relation.
    convert = program + "\n" + "\n".join(".output {}(IO=parquet)".format(r) for r in inputs) + "\n"
    # 2. The same program reading Parquet instead of CSV.
    parquet_lines = []
    for line in lines:
        m = INPUT_RE.match(line)
        parquet_lines.append("{}.input {}(IO=parquet)".format(m.group(1), m.group(2)) if m else line)
    (work / "convert.dl").write_text(convert, encoding="utf-8")
    (work / "parquet.dl").write_text("\n".join(parquet_lines), encoding="utf-8")
    (work / "csv.dl").write_text(program, encoding="utf-8")

    facts = test_dir / "facts"
    csv_out = fresh_dir(work / "csv_out")
    pq_facts = fresh_dir(work / "parquet_facts")
    pq_out = fresh_dir(work / "parquet_out")
    include = ["-I", str(test_dir)]
    run_souffle(args, work / "csv.dl", work, include + ["-F", str(facts), "-D", str(csv_out)])
    run_souffle(args, work / "convert.dl", work, include + ["-F", str(facts), "-D", str(pq_facts)])
    run_souffle(args, work / "parquet.dl", work, include + ["-F", str(pq_facts), "-D", str(pq_out)])
    outputs = sorted(p.stem for p in csv_out.glob("*.csv"))
    if not outputs:
        raise TestFailure("no CSV outputs produced by " + test_name)
    compare_csv(csv_out, pq_out, outputs)
    print("compared {} outputs, {} inputs".format(len(outputs), len(inputs)))


def case_errors(args, work):
    """Schema mismatches and bad parameters are reported clearly."""
    shutil.copy(pathlib.Path(args.src) / "types.dl", work / "types.dl")
    instantiate(pathlib.Path(args.src) / "roundtrip_write.dl", work / "write.dl",
                COMPRESSION="snappy", ROW_GROUP_SIZE=1000)
    data = fresh_dir(work / "data")
    run_souffle(args, work / "write.dl", work, ["-D", str(data)])

    def expect(name, text, error, extra=(), ok=False):
        path = work / (name + ".dl")
        path.write_text(text, encoding="utf-8")
        run_souffle(args, path, work, ["-F", str(data), "-D", str(work)] + list(extra),
                    expect_ok=ok, expect_error=error)

    expect("wrong_type", '.decl Sym(x:number)\n.input Sym(IO=parquet)\n.output Sym\n',
           "has type string but attribute 'x' has Soufflé type number")
    expect("wrong_name", '.decl Sym(y:symbol)\n.input Sym(IO=parquet)\n.output Sym\n',
           "does not match attribute 'y'")
    expect("ignore_name", '.decl Sym(y:symbol)\n.input Sym(IO=parquet, check_names=false)\n.output Sym\n',
           None, ok=True)
    expect("wrong_arity", '.decl Sym(x:symbol, y:symbol)\n.input Sym(IO=parquet)\n.output Sym\n',
           "file has 1 columns")
    expect("float_as_int", '.decl Flt(x:number)\n.input Flt(IO=parquet)\n.output Flt\n',
           "has Soufflé type number")
    # records and ADTs are stored as their CSV text and read back
    rec_types = ('.type R = [a:number, s:symbol, r:R]\n.type T = A {} | B {x:number, y:symbol}\n'
                 '.decl X(n:number, r:R, t:T)\n')
    expect("record_out", rec_types + 'X(1, [2, "two", [3, "three", nil]], $B(4, "four")).\nX(5, nil, $A()).\n'
           '.output X(IO=parquet)\n.output X(IO=file, filename="X.ref.csv")\n', None, ok=True)
    expect("record_in", rec_types + '.input X(IO=parquet, filename="' + str(work / "X.parquet") + '")\n'
           '.output X(IO=file, filename="X.back.csv")\n', None, ok=True)
    if sorted_lines(work / "X.ref.csv") != sorted_lines(work / "X.back.csv") or \
            len(sorted_lines(work / "X.ref.csv")) < 3:
        raise TestFailure("record/ADT round trip differs")
    expect("missing_file", '.decl Nope(x:number)\n.input Nope(IO=parquet)\n.output Nope\n',
           "Cannot open fact file")
    expect("missing_file_nowarn", '.decl Nope(x:number)\n.input Nope(IO=parquet)\n.output Nope\n',
           None, extra=["-w"], ok=True)
    expect("bad_compression", '.decl X(x:number)\nX(1).\n.output X(IO=parquet, compression="lzma")\n',
           "unknown compression 'lzma'")
    expect("bad_row_group", '.decl X(x:number)\nX(1).\n.output X(IO=parquet, row_group_size=0)\n',
           "row_group_size must be an integer >= 1")
    expect("not_parquet", '.decl Num(x:number)\n.input Num(IO=parquet, filename="Num.csv")\n.output Num\n',
           "Parquet file")
    expect("unwritable", '.decl X(x:number)\nX(1).\n.output X(IO=parquet, filename="/nonexistent-dir/x.parquet")\n',
           "cannot open for writing")


def case_interop(args, work):
    """Read files written by another Parquet writer (pyarrow; see fixtures/make_fixtures.py)."""
    fixtures = pathlib.Path(args.src) / "fixtures"
    wide = args.wide
    out = fresh_dir(work / "out")
    prog = work / "interop.dl"
    prog.write_text(
        '.decl foreign(id:number, cnt:unsigned, score:float, label:symbol, tag:symbol)\n'
        '.input foreign(IO=parquet)\n'
        '.output foreign(IO=file)\n', encoding="utf-8")
    run_souffle(args, prog, work, ["-F", str(fixtures), "-D", str(out)])
    expected = fixtures / "foreign.expected.csv"
    if sorted_lines(expected) != sorted_lines(out / "foreign.csv"):
        raise TestFailure("interop output differs from " + str(expected))

    prog = work / "nulls.dl"
    prog.write_text('.decl with_nulls(id:number, label:symbol)\n.input with_nulls(IO=parquet)\n'
                    '.output with_nulls\n', encoding="utf-8")
    run_souffle(args, prog, work, ["-F", str(fixtures), "-D", str(out)], expect_ok=False,
                expect_error="contains null values")

    prog = work / "range.dl"
    prog.write_text('.decl out_of_range(v:number)\n.input out_of_range(IO=parquet)\n'
                    '.output out_of_range\n', encoding="utf-8")
    if wide:
        run_souffle(args, prog, work, ["-F", str(fixtures), "-D", str(out)])
    else:
        run_souffle(args, prog, work, ["-F", str(fixtures), "-D", str(out)], expect_ok=False,
                    expect_error="does not fit the 32-bit Soufflé type")

    prog = work / "negative_unsigned.dl"
    prog.write_text('.decl out_of_range(v:unsigned)\n.input out_of_range(IO=parquet)\n'
                    '.output out_of_range\n', encoding="utf-8")
    run_souffle(args, prog, work, ["-F", str(fixtures), "-D", str(out)], expect_ok=False,
                expect_error="does not fit")


def run_souffle_env(args, program, workdir, env, extra=(), compile_flags=()):
    """Run Soufflé with extra environment variables; in compiled mode build with -o and run the binary."""
    full_env = dict(os.environ)
    for k in ("SOUFFLE_IO_DEFAULT", "SOUFFLE_IO_DEFAULT_INPUT", "SOUFFLE_IO_DEFAULT_OUTPUT"):
        full_env.pop(k, None)
    full_env.update(env)
    base = [args.souffle] + (["-M", "WIDE=1"] if args.wide else []) + list(compile_flags)
    if args.mode == "compiled":
        exe = pathlib.Path(workdir) / (pathlib.Path(program).stem + "_bin")
        build = base + ["-o", str(exe), str(program)]
        proc = subprocess.run(build, cwd=workdir, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                              errors="replace", env=full_env)
        if proc.returncode != 0:
            raise TestFailure("compile failed:\n{}\n{}".format(" ".join(build), proc.stdout + proc.stderr))
        cmd = [str(exe)] + list(extra)
    else:
        cmd = base + list(extra) + [str(program)]
    proc = subprocess.run(cmd, cwd=workdir, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          errors="replace", env=full_env)
    if proc.returncode != 0:
        raise TestFailure("souffle failed ({}) env={}:\n{}\n{}".format(proc.returncode, env, " ".join(cmd),
                                                                     proc.stdout + proc.stderr))
    return proc.stdout + proc.stderr


IODEFAULT_RELATIONS = ["Num", "Uns", "Flt", "Sym", "Mixed", "Sub", "Empty", "NullTrue", "NullFalse"]


def case_iodefault(args, work):
    """Plain .input/.output directives switched to Parquet by SOUFFLE_IO_DEFAULT* and --io-default."""
    shutil.copy(pathlib.Path(args.src) / "types.dl", work / "types.dl")
    instantiate(pathlib.Path(args.src) / "roundtrip_write.dl", work / "ref.dl", COMPRESSION="snappy",
                ROW_GROUP_SIZE=1000)
    ref = fresh_dir(work / "ref")  # reference CSV outputs
    run_souffle(args, work / "ref.dl", work, ["-D", str(ref)])

    # 1. plain .output switched to Parquet at run time; explicit IO=file stays CSV; a .csv filename
    #    becomes .parquet
    facts = (work / "ref.dl").read_text(encoding="utf-8").split("#define OUT")[0]
    write = facts + "".join(".output {}\n".format(r) for r in IODEFAULT_RELATIONS)
    write += ".decl Explicit(x:number)\nExplicit(1).\n.output Explicit(IO=file)\n"
    write += '.decl NumCopy(x:number)\nNumCopy(x) :- Num(x).\n.output NumCopy(filename="Copy.csv")\n'
    (work / "w.dl").write_text(write, encoding="utf-8")
    pq = fresh_dir(work / "pq")
    run_souffle_env(args, work / "w.dl", work, {"SOUFFLE_IO_DEFAULT": "parquet"}, ["-D", str(pq)])
    for r in IODEFAULT_RELATIONS + ["Copy"]:
        if not (pq / (r + ".parquet")).exists():
            raise TestFailure("missing {}.parquet".format(r))
        if (pq / (r + ".csv")).exists():
            raise TestFailure("unexpected {}.csv".format(r))
    if not (pq / "Explicit.csv").exists() or (pq / "Explicit.parquet").exists():
        raise TestFailure("explicit IO=file output was changed")

    # 2. plain .input (Uns with a .facts filename) read as Parquet; outputs as CSV
    read = '#include "types.dl"\n'
    for r in IODEFAULT_RELATIONS:
        read += '.input Uns(filename="Uns.facts")\n' if r == "Uns" else ".input {}\n".format(r)
        read += ".output {}\n".format(r)
    (work / "r.dl").write_text(read, encoding="utf-8")
    back = fresh_dir(work / "back")
    run_souffle_env(args, work / "r.dl", work, {"SOUFFLE_IO_DEFAULT_INPUT": "parquet"},
                    ["-F", str(pq), "-D", str(back)])
    compare_csv(ref, back, IODEFAULT_RELATIONS)

    # 3. mixed fact dir: Num and Uns only as CSV -> CSV fallback; specific variable beats the general one
    mixed = fresh_dir(work / "mixed")
    for r in IODEFAULT_RELATIONS:
        if r == "Num":
            shutil.copy(ref / "Num.csv", mixed / "Num.facts")
        elif r == "Uns":
            shutil.copy(ref / "Uns.csv", mixed / "Uns.facts")
        else:
            shutil.copy(pq / (r + ".parquet"), mixed / (r + ".parquet"))
    back2 = fresh_dir(work / "back2")
    run_souffle_env(args, work / "r.dl", work,
                    {"SOUFFLE_IO_DEFAULT": "parquet", "SOUFFLE_IO_DEFAULT_OUTPUT": "csv"},
                    ["-F", str(mixed), "-D", str(back2)])
    compare_csv(ref, back2, IODEFAULT_RELATIONS)

    # 4. compile-time --io-default=parquet; SOUFFLE_IO_DEFAULT_OUTPUT=csv switches outputs back to CSV
    back3 = fresh_dir(work / "back3")
    run_souffle_env(args, work / "r.dl", work, {"SOUFFLE_IO_DEFAULT_OUTPUT": "csv"},
                    ["-F", str(pq), "-D", str(back3)], compile_flags=["--io-default=parquet"])
    compare_csv(ref, back3, IODEFAULT_RELATIONS)
    back4 = fresh_dir(work / "back4")
    run_souffle_env(args, work / "r.dl", work, {}, ["-F", str(pq), "-D", str(back4)],
                    compile_flags=["--io-default-input=parquet"])
    compare_csv(ref, back4, IODEFAULT_RELATIONS)

    # 5. -D- still prints text to stdout
    out = run_souffle_env(args, work / "w.dl", work, {"SOUFFLE_IO_DEFAULT": "parquet"}, ["-D-"])
    if "plain" not in out:
        raise TestFailure("-D- did not print to stdout:\n" + out)

    # 6. SOUFFLE_IO_OVERRIDE also switches a directive that names IO=file
    ov = fresh_dir(work / "ov")
    (work / "ov.dl").write_text(write, encoding="utf-8")
    run_souffle_env(args, work / "ov.dl", work, {"SOUFFLE_IO_OVERRIDE_OUTPUT": "parquet"}, ["-D", str(ov)])
    if not (ov / "Explicit.parquet").exists() or (ov / "Explicit.csv").exists():
        raise TestFailure("SOUFFLE_IO_OVERRIDE_OUTPUT did not switch IO=file outputs")
    ov2 = fresh_dir(work / "ov2")
    run_souffle_env(args, work / "ov.dl", work, {}, ["-D", str(ov2)], compile_flags=["--io-override=parquet"])
    if not (ov2 / "Explicit.parquet").exists() or not (ov2 / "Mixed.parquet").exists():
        raise TestFailure("--io-override did not switch IO=file outputs")
    rd = '#include "types.dl"\n.input Num(IO=file, filename="Num.facts")\n.output Num\n'
    (work / "ovr.dl").write_text(rd, encoding="utf-8")
    ov3 = fresh_dir(work / "ov3")
    run_souffle_env(args, work / "ovr.dl", work, {"SOUFFLE_IO_OVERRIDE": "parquet",
                    "SOUFFLE_IO_OVERRIDE_OUTPUT": "csv"}, ["-F", str(pq), "-D", str(ov3)])
    compare_csv(ref, ov3, ["Num"])

    # 7. outputs switched this way use zstd (checked with pyarrow when available)
    try:
        import pyarrow.parquet as pqmod
    except ImportError:
        pqmod = None
    if pqmod is not None:
        codec = pqmod.ParquetFile(str(pq / "Mixed.parquet")).metadata.row_group(0).column(0).compression
        if codec.upper() != "ZSTD":
            raise TestFailure("Mixed.parquet codec is {}, expected ZSTD".format(codec))


def case_stream(args, work, row_group_size):
    """Outputs of a fixpoint loop with record/ADT columns, streamed to Parquet in compiled mode with 4
    threads: read back, they hold the same rows as the CSV outputs."""
    for name in ("stream_types.dl", "stream_read.dl"):
        shutil.copy(pathlib.Path(args.src) / name, work / name)
    instantiate(pathlib.Path(args.src) / "stream_write.dl", work / "write.dl", ROW_GROUP_SIZE=row_group_size)
    out1 = fresh_dir(work / "written")
    out2 = fresh_dir(work / "read")
    env = {"SOUFFLE_IO_STATS": "2", "SOUFFLE_IO_JOBS": "4"}  # streams need IO threads (also in ctest io1)
    log = run_souffle_env(args, work / "write.dl", work, env, ["-j4", "-D", str(out1)])
    if args.mode == "compiled":
        for rel in ("Chain", "Many"):
            if "io-stats: stream {} ".format(rel) not in log:
                raise TestFailure("{} was not streamed:\n{}".format(rel, log))
    run_souffle_env(args, work / "stream_read.dl", work, {}, ["-F", str(out1), "-D", str(out2)])
    for rel, rows in (("Chain", 2001), ("Many", 200110)):
        ref = sorted_lines(out1 / (rel + ".ref.csv"))
        back = sorted_lines(out2 / (rel + ".back.csv"))
        if ref != back:
            raise TestFailure("{}: Parquet rows differ from CSV rows".format(rel))
        if len(ref) != rows + 1:  # + the empty string after the last newline
            raise TestFailure("{}: {} rows, expected {}".format(rel, len(ref) - 1, rows))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--souffle", required=True)
    parser.add_argument("--mode", choices=["interpreted", "compiled"], required=True)
    parser.add_argument("--case", required=True)
    parser.add_argument("--src", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--evaluation", default=None)
    args = parser.parse_args()
    args.souffle = str(pathlib.Path(args.souffle).resolve())
    args.src = str(pathlib.Path(args.src).resolve())
    if args.evaluation:
        args.evaluation = str(pathlib.Path(args.evaluation).resolve())
    args.wide = is_wide(args.souffle)

    work = fresh_dir(args.work)
    case = args.case
    try:
        if case.startswith("roundtrip_"):
            _, compression, row_group_size = case.split("_")
            case_roundtrip(args, work, compression, int(row_group_size))
        elif case.startswith("large_"):
            case_large(args, work, case.split("_", 1)[1])
        elif case.startswith("csv_equivalence_"):
            case_csv_equivalence(args, work, case[len("csv_equivalence_"):])
        elif case.startswith("stream_"):
            case_stream(args, work, int(case.split("_")[1]))
        elif case == "errors":
            case_errors(args, work)
        elif case == "iodefault":
            case_iodefault(args, work)
        elif case == "interop":
            case_interop(args, work)
        else:
            raise TestFailure("unknown case " + case)
    except TestFailure as e:
        sys.stderr.write("FAIL {} ({}): {}\n".format(case, args.mode, e))
        return 1
    print("PASS {} ({})".format(case, args.mode))
    return 0


if __name__ == "__main__":
    sys.exit(main())
