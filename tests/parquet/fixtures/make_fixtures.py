#!/usr/bin/env python3
# Generates the Parquet fixtures used by the `interop` test case with pyarrow,
# i.e. files written by a Parquet implementation other than Soufflé.
# Run from this directory: python3 make_fixtures.py   (needs pyarrow)
import pyarrow as pa
import pyarrow.parquet as pq

# Mixed physical types: int64, uint8, double, plain (non-dictionary) string,
# large_string; several row groups.
ids = [1, -2, 3, 2147483647, -2147483648, 0, 42, -42, 7, 8]
counts = [0, 1, 2, 3, 4, 5, 6, 7, 8, 255]
scores = [0.5, -1.25, 3.0, 1024.75, 0.0, -0.5, 2.0, 8.5, 16.25, -32.0]
labels = ["a", "b", "c", "a", "b", "ünïcödé", "", "with space", "tab\tinside", "a"]
tags = ["x"] * 5 + ["y"] * 5
table = pa.table({
    "id": pa.array(ids, pa.int64()),
    "cnt": pa.array(counts, pa.uint8()),
    "score": pa.array(scores, pa.float64()),
    "label": pa.array(labels, pa.string()),
    "tag": pa.array(tags, pa.large_string()),
})
pq.write_table(table, "foreign.parquet", row_group_size=3, use_dictionary=["tag"], compression="zstd")


def fmt(v):
    return str(int(v)) if float(v).is_integer() else repr(v)


with open("foreign.expected.csv", "w", encoding="utf-8", newline="\n") as f:
    for row in zip(ids, counts, scores, labels, tags):
        f.write("\t".join([str(row[0]), str(row[1]), fmt(row[2]), row[3], row[4]]) + "\n")

pq.write_table(pa.table({"id": pa.array([1, 2], pa.int32()), "label": pa.array(["a", None], pa.string())}),
               "with_nulls.parquet")
pq.write_table(pa.table({"v": pa.array([1, 5000000000, -3], pa.int64())}), "out_of_range.parquet")
