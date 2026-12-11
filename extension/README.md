# Oasis Extension

DuckDB extension that reads Parquet through the Oasis SmartNIC. The main added functions are:

| Function | Description |
| --- | --- |
| `read_oasis(path)` | Scans a Parquet file through the accelerator. Supports projection and filter pushdown, including row-group pruning from Parquet statistics. |
| `oasis_stream_profile()` | Per-decoder handshake/starve/stall/idle cycle counters and the throughput derived from them. |

The `rdma://` file system is registered alongside them, so `read_oasis('rdma://file.parquet')`
reads from the configured RDMA file server.

## Settings

| Setting | Default | |
| --- | --- | --- |
| `oasis_logging_level` | `ERROR` | libSTF/ParCore/OAL verbosity; records pass through DuckDB's `logging_level` into `duckdb_logs` |
| `oasis_scheduler_num_streams` | all available | Streams the scheduler drives |
| `oasis_scheduler_queue_depth` | hardware FIFO depth | Column chunks (flows) in flight per stream, at most the hardware FIFO depth |
| `oasis_scan_groups_in_flight` | `16` | Row groups a scan keeps submitted but not yet collected, split across its workers |
| `oasis_rdma_server` | — | RDMA file server IP; required for `rdma://` |
| `oasis_rdma_port` | Coyote default | TCP port for the QP exchange |
| `oasis_narrow_transfer` | `false` | Decode BIGINT/DECIMAL column chunks whose statistics fit as INT32 and widen them on the CPU |
| `oasis_hw_pushdown` | `true` | Compare columns with constants in the decoders and drop the failing rows before the transfer, see [Hardware pushdown](#hardware-pushdown) |
| `oasis_hw_pushdown_join_bounds` | `true` | With `oasis_hw_pushdown`, also compare the min/max bounds that a hash join pushes into the scan of its probe side |
| `oasis_cast_pushdown` | `false` | Accept integer narrowing casts pushed into the scan when the file statistics fit, and decode the column to the narrow type |
| `oasis_defer_dict_decoding` | `false` | Transfer column chunks whose data pages are all dictionary-encoded as their dictionary and indices, and emit dictionary vectors |

## Hardware pushdown

With `oasis_hw_pushdown` and a bitstream that has the `FilterStage`, the decoders compare one column of a row group and write only the rows that pass, for every column of the row group. A filter column that the plan does not consume is not transferred.

The hardware takes the conjuncts of a column when:

- each compares the column with a constant (`=`, `<>`, `<`, `<=`, `>`, `>=`, `BETWEEN`), from the filter set of the scan, the equality that a hash join with one build key pushes or, with `oasis_hw_pushdown_join_bounds`, the min/max bounds of a hash join;
- the column is TINYINT, SMALLINT, INTEGER, BIGINT, DATE, DECIMAL (on INT32 or INT64), TIMESTAMP or TIME, not stored in milliseconds; the hardware also compares the filters of a join that read the column through a cast (excluding to UINTEGER)
- together they form one interval, or are a single `<>`;
- the statistics of the column chunk show no NULL.

The hardware filters a row group when the scan has no string column and the row group has at most 2^17 rows. A column of 8 or 16 bit values passes the `FilterStage` as 32 bit values and is narrowed behind it, so the transfer has the width of the column.

Pushed join filters by DuckDB:
- **min/max:** filter only when they drop more than 10% of the rows

## Building

Needs `Coyote`, `libstf`, `parcore` and `oasis` installed where CMake can find them.

```sh
make
```

produces `build/release/extension/oasis/oasis.duckdb_extension` plus a `duckdb` shell,
`libduckdb.so` and a `unittest` runner with the extension linked in. The scan uses DuckDB's
Parquet reader, which DuckDB does not export, so the loadable extension carries its own copy. It
loads into any DuckDB built from the same commit as `duckdb/` (with `allow_unsigned_extensions`).
Configure with `-DEN_SIMULATION=ON` to link the Coyote simulation library and run without an FPGA
(needs `xsim` and `COYOTE_SIM_DIR`).

## Testing

```sh
make test
```

Loading the extension opens the FPGA context, so the tests need a device or a simulation build.
See [test/README.md](test/README.md).

## Limitations

Fixed-width `INT32`, `INT64`, `FLOAT` and `DOUBLE` columns are decoded in hardware, and must be
`PLAIN` or hybrid-encoded. `BYTE_ARRAY` columns fall back to DuckDB's own column reader on the CPU, 
with any encoding. Column chunks may be `UNCOMPRESSED` or `SNAPPY`. Anything else is rejected at 
bind time.

NULLs in fixed-width columns are not supported — the hardware path does not read definition levels.
