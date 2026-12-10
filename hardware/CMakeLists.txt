cmake_minimum_required(VERSION 3.0)
project(oasis)

set(CYT_DIR ${CMAKE_SOURCE_DIR}/../parcore/libstf/coyote)
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} ${CYT_DIR}/cmake)

find_package(CoyoteHW REQUIRED)

# Number of ColumnChunkDecoders. The number of streams is equal to this in local mode. If RDMA is 
# enabled, there will be an additional RDMA bypass stream for the RDMAFileSystem
set(N_DECODERS 1 CACHE STRING "Number of ColumnChunkDecoders (default=1)")

# Include Coyote's RDMA stack during synthesis (disable with -DENABLE_RDMA=OFF)
option(ENABLE_RDMA "Enable RDMA stack" ON)

# Include the FilterStage behind each decoder, with its FilterConfig (disable with -DENABLE_FILTER=OFF)
option(ENABLE_FILTER "Enable the FilterStage" ON)

# Number of vFPGAs (user applications)
set(N_REGIONS 1)
set(EN_STRM 1)

if(ENABLE_RDMA)
    math(EXPR N_STREAMS "${N_DECODERS} + 1")
    set(EN_RDMA 1)
    set(N_RDMA_AXI ${N_STREAMS})
    set(N_STRM_AXI ${N_STREAMS})
else()
    set(EN_RDMA 0)
    set(N_STRM_AXI ${N_DECODERS})
endif()

# Build with optimization, since timing closure can be difficult
set(COMP_CORES 64)
set(BUILD_OPT 1)

# Target FPGA device (override with -DFDEV_NAME=v80 for the Alveo V80)
set(FDEV_NAME u55c CACHE STRING "Target FPGA device (u55c, v80, ...)")

# Enable 1 GiB huge pages in the TLB
set(TLBL_BITS 30)

validation_checks_hw()

# The options that the Oasis RTL reads go into a header in the build folder. Its folder joins the
# vFPGA folders, which Coyote takes relative to this one.
set(OASIS_CONFIG_DIR ${CMAKE_BINARY_DIR}/oasis_config)
if(ENABLE_FILTER)
    file(WRITE ${OASIS_CONFIG_DIR}/hdl/oasis_config.svh "`define OASIS_EN_FILTER\n")
else()
    file(WRITE ${OASIS_CONFIG_DIR}/hdl/oasis_config.svh "// ENABLE_FILTER=OFF\n")
endif()
file(RELATIVE_PATH OASIS_CONFIG_SRC ${CMAKE_SOURCE_DIR} ${OASIS_CONFIG_DIR})

load_apps (
    VFPGA_C0_0 "src ../parcore/libstf/hardware/src ../parcore/vhsnunzip/src ../parcore/hardware/src ../celeris/hardware/src ${OASIS_CONFIG_SRC}"
)

create_hw()
