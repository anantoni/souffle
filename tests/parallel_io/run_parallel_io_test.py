#!/usr/bin/env python3
# Souffle - A Datalog Compiler
# Copyright (c) 2026 The Souffle Developers. All rights reserved
# Licensed under the Universal Permissive License v 1.0 as shown at:
# - https://opensource.org/licenses/UPL
# - <souffle root>/licenses/SOUFFLE-UPL.txt

"""Integration tests for parallel IO (--io-jobs).

Each case runs a generated program with --io-jobs=1 (the sequential reference)
and with more IO threads, then compares outputs and error messages. Usage:

  run_parallel_io_test.py --souffle BIN --mode {interpreted,compiled} --case CASE --work WORK_DIR

Outputs are compared byte for byte where the file order does not depend on symbol
ids (relations without symbol columns, or files written in one block order), and as
sorted lines otherwise: symbols may be interned in a different order when inputs
are loaded concurrently, and relations are written in index order.
"""

import argparse
import gzip
import os
import pathlib
import random
import shutil
import subprocess
import sys

PARALLEL_JOBS = [4, 16]


class TestFailure(Exception):
    pass


def fresh_dir(path):
    path = pathlib.Path(path)
    if path.exists():
        shutil.rmtree(path)
    path.mkdir(parents=True)
    return path


def run(args, program, workdir, io_jobs, extra=(), expect_ok=True, env_jobs=None, env_extra=None):
    cmd = [args.souffle]
    if args.mode == "compiled":
        cmd.append("-c")
    # evaluation threads; PARALLEL_IO_TEST_EVAL_JOBS=1 avoids OpenMP (e.g. under ThreadSanitizer)
    cmd.extend(["-j" + os.environ.get("PARALLEL_IO_TEST_EVAL_JOBS", "4"), "--io-jobs={}".format(io_jobs)])
    cmd.extend(extra)
    cmd.append(str(program))
    env = dict(os.environ)
    env.pop("SOUFFLE_IO_JOBS", None)
    if env_jobs is not None:
        env["SOUFFLE_IO_JOBS"] = str(env_jobs)
    for key in ("SOUFFLE_IO_FAST_FORMAT", "SOUFFLE_STREAM_OUTPUT"):
        env.pop(key, None)
    env.update(env_extra or {})
    proc = subprocess.run(cmd, cwd=workdir, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    if expect_ok and proc.returncode != 0:
        raise TestFailure("souffle failed ({}): {}\n{}{}".format(
            proc.returncode, " ".join(cmd), proc.stdout.decode(errors="replace"),
            proc.stderr.decode(errors="replace")))
    return proc


def read_bytes(path):
    path = pathlib.Path(path)
    if path.suffix == ".gz":
        with gzip.open(path, "rb") as f:
            return f.read()
    return path.read_bytes()


def sorted_lines(path):
    return sorted(read_bytes(path).split(b"\n"))


def unique_sorted_lines(path):
    """Lines of a facts file as a relation (a set) holds them."""
    return sorted(set(read_bytes(path).split(b"\n")) | {b""})


LIVE_FILE = "souffle-live.jsonl"


def compare_dirs(ref, other, exact=()):
    """Every file in ref must exist in other with the same lines (same bytes for `exact` names)."""
    ref, other = pathlib.Path(ref), pathlib.Path(other)
    # the live run data file (LiveStats.h) holds timings, not program output
    names = sorted(p.name for p in ref.iterdir() if p.name != LIVE_FILE)
    other_names = sorted(p.name for p in other.iterdir() if p.name != LIVE_FILE)
    if names != other_names:
        raise TestFailure("different output files: {} vs {}".format(names, other_names))
    for name in names:
        if name.endswith(".parquet"):
            continue  # compared through a CSV dump
        if name in exact:
            if read_bytes(ref / name) != read_bytes(other / name):
                raise TestFailure("{} differs byte-wise".format(other / name))
        elif sorted_lines(ref / name) != sorted_lines(other / name):
            raise TestFailure("{} differs".format(other / name))


def write_facts(path, rows, delimiter="\t"):
    with open(path, "w", encoding="utf-8", newline="") as f:
        for row in rows:
            f.write(delimiter.join(str(v) for v in row) + "\n")


KINDS = {"number": "n", "unsigned": "u", "float": "f", "symbol": "s"}


def value(kind, i, rnd):
    if kind == "number":
        return rnd.randint(-10**6, 10**6)
    if kind == "unsigned":
        return rnd.randint(0, 10**6)
    if kind == "float":
        return (2 * rnd.randint(-1000, 1000) + 1) / 8.0  # never integral: printed as written
    return "sym_{}_{}".format(rnd.randint(0, 5000), "x" * (i % 37))


def make_relations(rnd, count, big_rows):
    """(name, attribute kinds, row count) for `count` relations, the first ones big."""
    rels = []
    kinds = list(KINDS)
    for r in range(count):
        arity = {0: 2, 1: 5}.get(r, 1 + r % 5)
        attrs = [kinds[(r + a) % len(kinds)] for a in range(arity)]
        rows = big_rows if r < 2 else (0 if r % 11 == 5 else rnd.randint(1, 3000))
        rels.append(("R{}".format(r), attrs, rows))
    return rels


def decl(name, attrs):
    return ".decl {}({})".format(name, ", ".join("a{}:{}".format(i, k) for i, k in enumerate(attrs)))


def case_many_relations(args, work):
    """60 relations in and out (two with > 65536 rows and > 4 MB of input), a join, nullary relations."""
    rnd = random.Random(7)
    facts = fresh_dir(work / "facts")
    rels = make_relations(rnd, 60, 150000)
    lines = []
    for name, attrs, rows in rels:
        lines.append(decl(name, attrs))
        lines.append(".input {}".format(name))
        lines.append(decl("Out" + name, attrs))
        lines.append(".output Out{}".format(name))
        vars_ = ", ".join("x{}".format(i) for i in range(len(attrs)))
        lines.append("Out{}({}) :- {}({}).".format(name, vars_, name, vars_))
        write_facts(facts / (name + ".facts"), [[value(k, i, rnd) for k in attrs] for i in range(rows)])
    # a join over the two big relations and nullary relations
    lines += [
        ".decl J(a:number)", ".output J",
        "J(a) :- R0(a, _), R1(_, _, _, a, _).",
        ".decl NTrue()", ".output NTrue", "NTrue() :- R0(_, _).",
        ".decl NFalse()", ".output NFalse", "NFalse() :- R0(_, _), 1 = 2.",
    ]
    program = work / "many.dl"
    program.write_text("\n".join(lines) + "\n", encoding="utf-8")
    exact = ["Out" + n + ".csv" for n, attrs, _ in rels if "symbol" not in attrs] + ["NTrue.csv", "NFalse.csv"]
    ref = fresh_dir(work / "out1")
    run(args, program, work, 1, ["-F", str(facts), "-D", str(ref)])
    for name, attrs, rows in rels:
        if sorted_lines(ref / ("Out" + name + ".csv")) != unique_sorted_lines(facts / (name + ".facts")):
            raise TestFailure("Out{} does not match its input".format(name))
    for jobs in PARALLEL_JOBS:
        out = fresh_dir(work / "out{}".format(jobs))
        run(args, program, work, jobs, ["-F", str(facts), "-D", str(out)])
        compare_dirs(ref, out, exact)


SPECIAL = r"""
.decl Empty(x:symbol, y:number)
.input Empty
.decl Hdr(x:symbol, y:number)
.input Hdr(headers=true)
.decl Rfc(x:symbol, y:symbol)
.input Rfc(rfc4180=true, delimiter=",")
.decl Comma(x:number, y:number)
.input Comma(delimiter=",")
.decl OutEmpty(x:symbol, y:number)
.output OutEmpty
OutEmpty(x, y) :- Empty(x, y).
.decl OutHdr(x:symbol, y:number)
.output OutHdr(headers=true)
OutHdr(x, y) :- Hdr(x, y).
.decl OutRfc(x:symbol, y:symbol)
.output OutRfc(rfc4180=true)
OutRfc(x, y) :- Rfc(x, y).
.decl OutComma(x:number, y:number)
.output OutComma(delimiter=",")
.output OutComma(IO=file, filename="OutComma.csv.gz", compress=true)
OutComma(x, y) :- Comma(x, y).
.decl Size(x:number)
.printsize Size
Size(x) :- Comma(x, _).
.decl Nil()
.output Nil
"""


def case_special(args, work):
    """Empty files, headers, rfc4180 multi-line fields, delimiters, gzip, printsize, an empty nullary relation."""
    facts = fresh_dir(work / "facts")
    (facts / "Empty.facts").write_text("", encoding="utf-8")
    (facts / "Hdr.facts").write_text("x\ty\nabc\t1\nde f\t2\n", encoding="utf-8")
    (facts / "Rfc.facts").write_text('"multi\nline",b\n"with ""quote""",c\nplain,"d,e"\n', encoding="utf-8")
    write_facts(facts / "Comma.facts", [[i, i * 3] for i in range(100000)], delimiter=",")
    program = work / "special.dl"
    program.write_text(SPECIAL, encoding="utf-8")
    ref = fresh_dir(work / "out1")
    p1 = run(args, program, work, 1, ["-F", str(facts), "-D", str(ref)])
    exact = ["OutEmpty.csv", "OutHdr.csv", "OutComma.csv", "OutComma.csv.gz", "Nil.csv"]
    for jobs in PARALLEL_JOBS:
        out = fresh_dir(work / "out{}".format(jobs))
        p = run(args, program, work, jobs, ["-F", str(facts), "-D", str(out)])
        compare_dirs(ref, out, exact)
        if p.stdout != p1.stdout:
            raise TestFailure("printsize output differs:\n{}\nvs\n{}".format(p1.stdout, p.stdout))
    if b"multi\nline" not in read_bytes(ref / "OutRfc.csv"):
        raise TestFailure("rfc4180 multi-line field lost")


def case_same_file(args, work):
    """Several stores to one file must keep program order (last one wins), as with --io-jobs=1."""
    facts = fresh_dir(work / "facts")
    write_facts(facts / "A.facts", [[i] for i in range(200000)])
    program = work / "same.dl"
    program.write_text("\n".join([
        ".decl A(x:number)", ".input A",
        ".decl B(x:number)", '.output B(filename="same.csv")', "B(x) :- A(x), x < 100000.",
        ".decl C(x:number)", '.output C(filename="same.csv")', "C(x) :- B(x), x < 10.",
        ".decl D(x:number)", '.output D(filename="same.csv")', "D(x) :- C(x), x < 5.",
    ]) + "\n", encoding="utf-8")
    ref = fresh_dir(work / "out1")
    run(args, program, work, 1, ["-F", str(facts), "-D", str(ref)])
    for jobs in PARALLEL_JOBS:
        out = fresh_dir(work / "out{}".format(jobs))
        run(args, program, work, jobs, ["-F", str(facts), "-D", str(out)])
        compare_dirs(ref, out, ["same.csv"])


def case_errors(args, work):
    """Load and store errors: same exit code and message as with --io-jobs=1."""
    facts = fresh_dir(work / "facts")
    # a bad value far into a file of > 4 MB, so that it is not in the first parsed block
    rows = [[i, "s{}_{}".format(i, "y" * 40)] for i in range(200000)]
    rows[150001][0] = "notanumber"
    write_facts(facts / "Bad.facts", rows)
    write_facts(facts / "Good.facts", [[i] for i in range(1000)])
    programs = {
        "bad_value": (".decl Good(x:number)\n.input Good\n.decl Bad(x:number, y:symbol)\n.input Bad\n"
                      ".decl O(x:number)\n.output O\nO(x) :- Bad(x, _), Good(x).\n", []),
        "missing_file": (".decl Good(x:number)\n.input Good\n.decl Missing(x:number)\n.input Missing\n"
                         ".decl O(x:number)\n.output O\nO(x) :- Missing(x).\nO(x) :- Good(x).\n", []),
        # the store of O fails (missing directory); P is computed after O
        "bad_output_file": (".decl Good(x:number)\n.input Good\n.decl O(x:number)\n"
                            '.output O(filename="no/such/dir/O.csv")\n'
                            ".decl P(x:number)\n.output P\nO(x) :- Good(x).\nP(x) :- O(x), x < 3.\n", []),
        "bad_parquet_file": (".decl Good(x:number)\n.input Good\n.decl O(x:number)\n"
                             '.output O(IO=parquet, filename="no/such/dir/O.parquet")\n'
                             ".decl P(x:number)\n.output P\nO(x) :- Good(x).\nP(x) :- O(x), x < 3.\n", []),
    }
    if os.path.exists("/dev/full"):
        # every write fails with ENOSPC: a full disk must be an error, not a short file
        for name, opts in [("full_disk", ""), ("full_disk_gz", ", compress=true")]:
            programs[name] = (".decl Good(x:number)\n.input Good\n.decl O(x:number)\n"
                              '.output O(filename="/dev/full"' + opts + ')\n'
                              ".decl P(x:number)\n.output P\nO(x) :- Good(x).\nP(x) :- O(x), x < 3.\n", [])
    for name, (text, extra) in programs.items():
        program = work / (name + ".dl")
        program.write_text(text, encoding="utf-8")
        # same output directory for every run: messages may contain paths
        out = work / (name + "_out")
        fresh_dir(out)
        p1 = run(args, program, work, 1, ["-F", str(facts), "-D", str(out)] + extra, expect_ok=False)
        if p1.returncode == 0:
            raise TestFailure("{}: expected an error with --io-jobs=1".format(name))
        for jobs in PARALLEL_JOBS:
            fresh_dir(out)
            p = run(args, program, work, jobs, ["-F", str(facts), "-D", str(out)] + extra, expect_ok=False)
            if p.returncode != p1.returncode:
                raise TestFailure("{}: exit code {} vs {}".format(name, p.returncode, p1.returncode))
            if p.stderr != p1.stderr:
                raise TestFailure("{}: stderr differs:\n{}\nvs\n{}".format(
                    name, p1.stderr.decode(errors="replace"), p.stderr.decode(errors="replace")))
    # the bad value is reported with its line number
    p = run(args, work / "bad_value.dl", work, 16, ["-F", str(facts), "-D", str(work / "bad_value_out")],
            expect_ok=False)
    if b"in line 150002" not in p.stderr:
        raise TestFailure("line number missing: " + p.stderr.decode(errors="replace"))


def case_options(args, work):
    """--io-jobs validation, SOUFFLE_IO_JOBS, and --io-jobs of compiled binaries."""
    facts = fresh_dir(work / "facts")
    write_facts(facts / "A.facts", [["a{}".format(i), i] for i in range(70000)])
    program = work / "opt.dl"
    program.write_text(".decl A(x:symbol, y:number)\n.input A\n.decl B(x:symbol, y:number)\n.output B\n"
                       "B(x, y) :- A(x, y).\n", encoding="utf-8")
    if args.mode == "interpreted":
        for bad in ["0", "-2", "abc"]:
            proc = subprocess.run([args.souffle, "--io-jobs=" + bad, str(program)], cwd=work,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if proc.returncode == 0 or b"--io-jobs" not in proc.stderr:
                raise TestFailure("--io-jobs={} accepted".format(bad))
        ref = fresh_dir(work / "out1")
        run(args, program, work, 1, ["-F", str(facts), "-D", str(ref)])
        # SOUFFLE_IO_JOBS without --io-jobs
        out = fresh_dir(work / "out_env")
        cmd = [args.souffle, "-F", str(facts), "-D", str(out), str(program)]
        env = dict(os.environ, SOUFFLE_IO_JOBS="8", SOUFFLE_IO_STATS="1")
        proc = subprocess.run(cmd, cwd=work, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        if proc.returncode != 0 or b"io-jobs=8" not in proc.stderr:
            raise TestFailure("SOUFFLE_IO_JOBS not used: " + proc.stderr.decode(errors="replace"))
        compare_dirs(ref, out)
        return
    # compiled: a binary built without --io-jobs takes --io-jobs at run time
    binary = work / "opt_bin"
    proc = subprocess.run([args.souffle, "-o", str(binary), str(program)], cwd=work,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        raise TestFailure("compilation failed: " + proc.stderr.decode(errors="replace"))
    outs = {}
    for flag in ["--io-jobs=1", "--io-jobs=8"]:
        out = fresh_dir(work / ("out" + flag[-1]))
        env = dict(os.environ, SOUFFLE_IO_STATS="1")
        env.pop("SOUFFLE_IO_JOBS", None)
        proc = subprocess.run([str(binary), flag, "-F", str(facts), "-D", str(out)], cwd=work,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        if proc.returncode != 0 or ("io-jobs=" + flag[-1]).encode() not in proc.stderr:
            raise TestFailure("{} failed: {}".format(flag, proc.stderr.decode(errors="replace")))
        outs[flag] = out
    compare_dirs(outs["--io-jobs=1"], outs["--io-jobs=8"])
    proc = subprocess.run([str(binary), "--io-jobs=0"], cwd=work, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode == 0:
        raise TestFailure("compiled binary accepted --io-jobs=0")


def case_parquet(args, work):
    """Parquet in and out (several row groups and batches); outputs compared through CSV dumps."""
    rnd = random.Random(11)
    facts = fresh_dir(work / "facts")
    rels = make_relations(rnd, 24, 300000)
    lines_csv2pq, lines_main, lines_dump = [], [], []
    for name, attrs, rows in rels:
        vars_ = ", ".join("x{}".format(i) for i in range(len(attrs)))
        write_facts(facts / (name + ".facts"), [[value(k, i, rnd) for k in attrs] for i in range(rows)])
        lines_csv2pq += [decl(name, attrs), ".input {}".format(name),
                         decl("P" + name, attrs), ".output P{}(IO=parquet, row_group_size=50000)".format(name),
                         "P{}({}) :- {}({}).".format(name, vars_, name, vars_)]
        lines_main += [decl("P" + name, attrs), ".input P{}(IO=parquet)".format(name),
                       decl("Q" + name, attrs), ".output Q{}(IO=parquet, compression=zstd)".format(name),
                       "Q{}({}) :- P{}({}).".format(name, vars_, name, vars_)]
        lines_dump += [decl("Q" + name, attrs), ".input Q{}(IO=parquet)".format(name),
                       decl("D" + name, attrs), ".output D{}".format(name),
                       "D{}({}) :- Q{}({}).".format(name, vars_, name, vars_)]
    for fname, lines in [("csv2pq.dl", lines_csv2pq), ("main.dl", lines_main), ("dump.dl", lines_dump)]:
        (work / fname).write_text("\n".join(lines) + "\n", encoding="utf-8")
    pq = fresh_dir(work / "pq")
    run(args, work / "csv2pq.dl", work, 1, ["-F", str(facts), "-D", str(pq)])
    dumps = {}
    for jobs in [1] + PARALLEL_JOBS:
        out = fresh_dir(work / "out{}".format(jobs))
        run(args, work / "main.dl", work, jobs, ["-F", str(pq), "-D", str(out)])
        dump = fresh_dir(work / "dump{}".format(jobs))
        run(args, work / "dump.dl", work, 1, ["-F", str(out), "-D", str(dump)])
        dumps[jobs] = dump
    for name, attrs, rows in rels:
        if sorted_lines(dumps[1] / ("D" + name + ".csv")) != unique_sorted_lines(facts / (name + ".facts")):
            raise TestFailure("D{} does not match its input".format(name))
    for jobs in PARALLEL_JOBS:
        compare_dirs(dumps[1], dumps[jobs])


OUTPUT_FLAGS = r"""
.type Pair = [a:number, b:symbol]
.type Ctx = [p:Pair, u:unsigned]
.type Chain = [head:number, tail:Chain]
.decl Edge(x:number, y:number)
.input Edge
// recursive, record columns: written while computed with SOUFFLE_STREAM_OUTPUT=1
.decl Reach(x:number, y:number, c:Ctx, s:symbol)
.output Reach(headers=true)
Reach(x, y, [[x, "e"], as(y, unsigned)], cat("s", to_string(y % 97))) :- Edge(x, y).
Reach(x, z, [[y, "r"], as(z, unsigned)], s) :- Reach(x, y, _, s), Edge(y, z), x < 40.
// recursive, recursive record type
.decl Lists(n:number, l:Chain)
.output Lists(delimiter=",")
Lists(0, nil).
Lists(n + 1, [n, l]) :- Lists(n, l), n < 50.
// recursive, numbers only: written in index order as always
.decl Dist(x:number, y:number, d:number)
.output Dist
Dist(x, y, 1) :- Edge(x, y), x < 30.
Dist(x, z, d + 1) :- Dist(x, y, d), Edge(y, z), d < 4.
// floats and rfc4180 keep the iostream formatter
.decl Fl(x:number, f:float)
.output Fl
Fl(x, to_float(x) / 7.0) :- Edge(x, _), x < 1000.
.decl Quoted(p:Pair, s:symbol)
.output Quoted(rfc4180=true)
Quoted([x, "a\"b"], "q,r") :- Edge(x, _), x < 100.
.decl Signs(x:number, u:unsigned)
.output Signs
Signs(-x, as(x, unsigned)) :- Edge(x, _).
"""


def case_output_flags(args, work):
    """Fast formatter and streamed outputs (run-time flags) against the plain writer."""
    rnd = random.Random(11)
    facts = fresh_dir(work / "facts")
    write_facts(facts / "Edge.facts", [[i, (i * 7 + rnd.randint(1, 50)) % 20000] for i in range(20000)] +
                [[i, i + 1] for i in range(20000)])
    program = work / "flags.dl"
    program.write_text(OUTPUT_FLAGS, encoding="utf-8")
    ref = fresh_dir(work / "out1")
    run(args, program, work, 1, ["-F", str(facts), "-D", str(ref)])
    exact = ["Dist.csv", "Fl.csv", "Signs.csv"]
    variants = [
        {},  # defaults: fast formatter and streamed outputs
        {"SOUFFLE_IO_FAST_FORMAT": "0", "SOUFFLE_STREAM_OUTPUT": "0"},
        {"SOUFFLE_IO_FAST_FORMAT": "0"},
        {"SOUFFLE_STREAM_OUTPUT": "0"},
    ]
    for k, flags in enumerate(variants):
        out = fresh_dir(work / "flags{}".format(k))
        run(args, program, work, 4, ["-F", str(facts), "-D", str(out)], env_extra=flags)
        compare_dirs(ref, out, exact)
        if read_bytes(out / "Reach.csv").split(b"\n")[0] != read_bytes(ref / "Reach.csv").split(b"\n")[0]:
            raise TestFailure("header of Reach.csv is not the first line with {}".format(flags))
    if len(read_bytes(ref / "Reach.csv")) < 4 * 1024 * 1024:
        raise TestFailure("Reach.csv too small to have several blocks")


SAME_RELATION_RUNS = 20


def case_same_relation(args, work):
    """Several .input statements of one relation (one file twice, files that overlap): the
    relation holds the union, as with --io-jobs=1. Two loads into one relation must not run at
    once (both used to see it empty and bulk load it: abort on btree::bulkLoad's assert(empty())
    or a tree built twice). A race, so the parallel runs are repeated."""
    rnd = random.Random(11)
    facts = fresh_dir(work / "facts")
    write_facts(facts / "A1.facts", [[i] for i in range(0, 300000)])
    write_facts(facts / "A2.facts", [[i] for i in range(150000, 450000)])
    write_facts(facts / "P1.facts", [[i, "p{}".format(rnd.randint(0, 999))] for i in range(120000)])
    write_facts(facts / "P2.facts", [[i, "p{}".format(rnd.randint(0, 999))] for i in range(60000, 180000)])
    program = work / "samerel.dl"
    program.write_text("\n".join([
        ".decl A(x:number)",
        '.input A(filename="A1.facts")', '.input A(filename="A1.facts")', '.input A(filename="A2.facts")',
        ".decl P(x:number, y:symbol)",
        '.input P(filename="P1.facts")', '.input P(filename="P2.facts")',
        ".decl OutA(x:number)", ".output OutA", "OutA(x) :- A(x).",
        ".decl OutP(x:number, y:symbol)", ".output OutP", "OutP(x, y) :- P(x, y).",
        ".decl N(n:number)", ".output N", "N(n) :- n = count : A(_).",
    ]) + "\n", encoding="utf-8")
    union_a = sorted(set(read_bytes(facts / "A1.facts").split(b"\n")) | set(read_bytes(facts / "A2.facts").split(b"\n")))
    union_p = sorted(set(read_bytes(facts / "P1.facts").split(b"\n")) | set(read_bytes(facts / "P2.facts").split(b"\n")))

    def check(out):
        if sorted_lines(out / "OutA.csv") != union_a:
            raise TestFailure("{} is not the union of A's inputs".format(out / "OutA.csv"))
        if sorted_lines(out / "OutP.csv") != union_p:
            raise TestFailure("{} is not the union of P's inputs".format(out / "OutP.csv"))
        if read_bytes(out / "N.csv") != b"450000\n":
            raise TestFailure("{}: count of A is {!r}".format(out / "N.csv", read_bytes(out / "N.csv")))

    ref = fresh_dir(work / "out1")
    run(args, program, work, 1, ["-F", str(facts), "-D", str(ref)])
    check(ref)
    if args.mode == "interpreted":
        for jobs in PARALLEL_JOBS:
            out = fresh_dir(work / "out{}".format(jobs))
            run(args, program, work, jobs, ["-F", str(facts), "-D", str(out)])
            check(out)
        return
    # compiled: build once, run the binary many times (the bulk load of compiled programs raced)
    binary = work / "samerel_bin"
    proc = subprocess.run([args.souffle, "-o", str(binary), str(program)], cwd=work,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        raise TestFailure("compilation failed: " + proc.stderr.decode(errors="replace"))
    env = dict(os.environ)
    env.pop("SOUFFLE_IO_JOBS", None)
    for i in range(SAME_RELATION_RUNS):
        jobs = PARALLEL_JOBS[i % len(PARALLEL_JOBS)]
        out = fresh_dir(work / "outrun")
        proc = subprocess.run([str(binary), "-j4", "--io-jobs={}".format(jobs), "-F", str(facts), "-D", str(out)],
                              cwd=work, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        if proc.returncode != 0:
            raise TestFailure("run {} (io-jobs {}) failed ({}): {}".format(
                i, jobs, proc.returncode, proc.stderr.decode(errors="replace")))
        check(out)


CASES = {
    "many_relations": case_many_relations,
    "special": case_special,
    "same_file": case_same_file,
    "same_relation": case_same_relation,
    "errors": case_errors,
    "options": case_options,
    "parquet": case_parquet,
    "output_flags": case_output_flags,
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--souffle", required=True)
    parser.add_argument("--mode", choices=["interpreted", "compiled"], required=True)
    parser.add_argument("--case", required=True, choices=sorted(CASES))
    parser.add_argument("--work", required=True)
    args = parser.parse_args()
    args.souffle = str(pathlib.Path(args.souffle).resolve())
    work = fresh_dir(args.work)
    try:
        CASES[args.case](args, work)
    except TestFailure as e:
        sys.stderr.write("FAIL {} ({}): {}\n".format(args.case, args.mode, e))
        return 1
    print("PASS {} ({})".format(args.case, args.mode))
    return 0


if __name__ == "__main__":
    sys.exit(main())
