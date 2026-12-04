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
    expect("record_out", '.type R = [a:number]\n.decl X(r:R)\nX([1]).\n.output X(IO=parquet)\n',
           "does not support record or ADT attributes")
    expect("adt_in", '.type T = A {} | B {x:number}\n.decl X(t:T)\n.input X(IO=parquet)\n.output X\n',
           "does not support record or ADT attributes")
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
        elif case == "errors":
            case_errors(args, work)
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
