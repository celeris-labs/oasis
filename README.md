<p align="center">
  <picture>
    <img src="img/oasis-logo-light.png" width=250>
  </picture>
</p>

[![SystemVerilog](https://img.shields.io/badge/SystemVerilog-IEEE%201800-blue.svg)](https://github.com/fpgasystems/libstf)
[![GitHub last commit](https://img.shields.io/github/last-commit/fpgasystems/libstf)](https://github.com/fpgasystems/libstf/commits/main)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)

# Oasis - Data Processing SmartNIC

Oasis is a data processing SmartNIC for data processing systems working on Parquet files. It
offloads Parquet decoding into the network data path of the compute node. The main components are: a
top-level hardware design that embeds [ParCore](https://github.com/celeris-labs/parcore) (hardware
Parquet decoder) into an RDMA-enabled [Coyote](https://github.com/fpgasystems/Coyote) vFPGA, a
software abstraction featuring a scheduler for easy integration into data processing systems, and a
DuckDB extension with a table function (scan operator) as an example integration into a real-world
database system.

The hardware component requires the ParCore submodule and its dependencies to be loaded by either 
cloning this repo with submodules directly:

```bash
git clone --recurse-submodules git@github.com:celeris-labs/oasis.git
```

Or initializing the submodules as a step after cloning:

```bash
git submodule update --init extension/duckdb
git submodule update --init extension/extension-ci-tools
git submodule update --init --recursive parcore
git submodule update --init celeris
```

## Hardware
The functionality of the hardware components can be verified with unit tests that are built on top
of the Coyote unit test framework. We also describe how to synthesize the hardware.

### Unit tests
To run the unit tests, a Vivado simulation project needs to be set up:

```bash
./scripts/setup_simulation.sh
```

After this script is finished, VSCode shows the unit tests as a test flask on the left side of the
UI. Run unit tests by clicking on the corresponding run button. The simulation project needs to be
regenerated whenever new files are added (also true for the dependencies).

### Synthesis
For synthesis, execute the following command (only tested for the build servers in the
[HACC](https://github.com/fpgasystems/hacc), i.e., `hacc-build-**`):

```bash
./scripts/synthesize.sh [--no-rdma] [--no-filter] [--decoders <number-of-decoders>] [--v80]
```

The script spins off the synthesis in the background in a new tmux session so the user can 
disconnect from the server without the synthesis stopping. You can check the progress in 
`hardware/build-**/bitgen.log`. It is expected that the synthesis takes multiple hours to finish 
sometimes not printing anything new to the log for a while. The finished bitstream will be available 
in `hardware/build-**/bitstreams/cyt_top.bit`.

### Filter
Each decoder is followed by a `FilterStage` (`hardware/src/hdl/filter_stage.sv`), which the DuckDB
extension uses to drop rows before the transfer (`oasis_hw_pushdown`, see
[extension/README.md](extension/README.md#hardware-pushdown)):

```
ColumnChunkDecoder -> FilterCompare -> FilterSelect -> FilterCompact -> TypedNDataCast -> output writer
```

`FilterCompare` compares every INT32 or INT64 value of a beat with a closed interval, `FilterSelect`
keeps the pass bits of a row group in a bitmap (2^17 rows) so that the next column chunks of the row
group on the same decoder drop the same rows, and `FilterCompact` packs the selected values. The
stage selects 32 bit values, so the software has the decoder emit a column of 8 or 16 bit values
as INT32 and the `TypedNDataCast` at the exit narrows the selected values (`exit` of `ctrl`). The
`FilterConfig` (config slot 3) queues one entry per column chunk, in the order of the column chunk
configurations:

| Register | Write, per decoder `d` at `3 * d` | Read |
|---|---|---|
| 0 | `lo`, holds its value | config ID |
| 1 | `hi`, holds its value | number of decoders |
| 2 | `ctrl`: bit 0 `emit`, 1 `store_sel`, 2 `load_sel`, 3 `negate`, 4 `compare`, 6 to 5 `exit` (0 as it is, 1 INT16, 2 BYTE) | depth of the FIFO |
| 3 | | rows of the selection bitmap |
| 4 | | features, one bit per optional unit (0) |

`-DENABLE_FILTER=OFF` (`--no-filter`) builds the design without the `FilterStage` and the
`FilterConfig`. The software then filters on the CPU and the decoder narrows.

### Programming the FPGA (in the HACC)
To program an FPGA, book one of the `hacc-u55c-**`, `hacc-gpu-v80-**` or `alveo-gpu-u55c-01` servers
respectively and clone the Coyote repo. Inside the Coyote repo, go to the driver folder and execute
`make -j`. Then, execute this command in the Coyote repo root:

```bash
./util/program_hacc_local.sh <bitstream> driver/build/coyote_driver.ko
```

To run Oasis on an AMD V80 FPGA (`hacc-gpu-v80-**`), there are some extra steps due to PCIe 5:

1. Program FPGA
2. Warm reboot
3. Insert driver

The easiest way to share bitstreams across servers is to copy them to `/scratch/<nethz-user>/...` 
which is available as a network mounted file system across servers.

## Software
The software consists of the Oasis software library and a DuckDB extension.

### Oasis library
The Oasis software library has dependencies on the Coyote, libSTF, and ParCore software libraries 
which need to be installed first. In case they are not installed already, libSTF also has a 
dependency on jemalloc that can be installed with `./parcore/libstf/scripts/install_jemalloc.sh`. 
The Oasis software library can be built as follows:

```bash
mkdir software/build
cmake -S software -B software/build
cmake --build software/build -j
```

On the HACC cluster, your home directory is a network mounted file system available across all 
server. So, if you want to install the library to e.g., `$HOME/opt`, you need to append 
`-DCMAKE_INSTALL_PREFIX=$HOME/opt` to the first `cmake` command and execute 
`cmake --install software/build` after the build.

### DuckDB extension
The DuckDB Oasis extension can be built as follows and requires the Oasis software library to be 
installed first:

```bash
cd extension
make -j
```

More details can be found in `extension/README.md`.

## Publications

If you use Oasis, please cite:

```
@article{journals/corr/abs-2608-02268,
  author       = {Jonas Dann and
                  Luca Tagliavini and
                  Gustavo Alonso},
  title        = {Oasis: Hiding the Cost of Querying Parquet Files in the Datapath},
  journal      = {CoRR},
  volume       = {abs/2608.02268},
  year         = {2026},
  doi          = {10.48550/ARXIV.2608.02268}
}
```

## License
The Oasis code is licensed under the terms in 
[LICENSE.md](https://github.com/celeris-labs/oasis/blob/main/LICENSE.md), which corresponds to the 
MIT Licence. Any contributions to Oasis will be accepted under the terms of the same license.
