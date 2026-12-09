cmake_minimum_required(VERSION 3.0)
project(oasis)

set(CYT_DIR ${CMAKE_SOURCE_DIR}/../parcore/libstf/coyote)
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} ${CYT_DIR}/cmake)

find_package(CoyoteHW REQUIRED)

# Number of ColumnChunkDecoders. The number of streams is equal to this in local mode. If RDMA is 
# enabled, there will be an additional RDMA bypass stream for the RDMAFileSystem
set(N_DECODERS 3 CACHE STRING "Number of ColumnChunkDecoders (default=3)")

# The first N_STRING_DECODERS of the decoders also decode strings (BYTE_ARRAY columns). Each writes
# its string heap on an additional output port.
option(ENABLE_STRING_DECODERS "Synthesize string decoders" ON)
set(N_STRING_DECODERS 2 CACHE STRING "Number of the decoders that also decode strings (default=2)")
if(ENABLE_STRING_DECODERS)
    set(OASIS_NUM_STRING_DECODERS ${N_STRING_DECODERS})
else()
    set(OASIS_NUM_STRING_DECODERS 0)
endif()
if(OASIS_NUM_STRING_DECODERS GREATER N_DECODERS)
    message(FATAL_ERROR "N_STRING_DECODERS (${N_STRING_DECODERS}) exceeds N_DECODERS (${N_DECODERS})")
endif()

# Include Coyote's RDMA stack during synthesis (disable with -DENABLE_RDMA=OFF)
option(ENABLE_RDMA "Enable RDMA stack" ON)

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

# The OutputWriter's interrupts carry the output port in 3 bits
math(EXPR OASIS_NUM_PORTS "${N_STRM_AXI} + ${OASIS_NUM_STRING_DECODERS}")
if(OASIS_NUM_PORTS GREATER 8)
    message(FATAL_ERROR "${OASIS_NUM_PORTS} output ports (streams plus string heaps), at most 8 are supported")
endif()

# The build options reach the vFPGA through a generated package. Coyote takes the app sources
# relative to this directory.
configure_file(${CMAKE_SOURCE_DIR}/oasis_config.sv.in ${CMAKE_BINARY_DIR}/oasis_config/hdl/oasis_config.sv @ONLY)
file(RELATIVE_PATH OASIS_CONFIG_DIR ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}/oasis_config)

# Build with optimization, since timing closure can be difficult
set(COMP_CORES 64)
set(BUILD_OPT 1)

# Network register stages (Coyote default 6). They pipeline the RDMA slice array, the RDMA memory
# AXI path and the network config slices. In placed u55c builds each of these spans at most ~2 clock
# regions plus one SLR0/SLR1 crossing, so 6 stages mostly add registers to the already full SLR1
# (build-54 failed routing there). 3 keeps one hop for the crossing and still halves the stages.
set(NR_N_S0 3)

# Dynamic host register stages towards the vFPGA (Coyote default 3). The last stage feeds the user 
# credit logic register to register across ~100 rows and two clock regions (build-61), so one more 
# stage gives the placer a register in between.
set(NR_DH_S1 4)

# Target FPGA device (override with -DFDEV_NAME=v80 for the Alveo V80)
set(FDEV_NAME u55c CACHE STRING "Target FPGA device (u55c, v80, ...)")

# Enable 1 GiB huge pages in the TLB
set(TLBL_BITS 30)

# vFPGA floorplan: pin each ColumnChunkDecoder to an SLR to avoid the cross-SLR
# scatter that wrecks timing in multi-decoder builds. The file is procedural Tcl, so
# it goes through Coyote's POST_LINK_TCL hook, which sources it right after every
# link_design (shell_link stage in link.tcl for our EN_PR=0 shell flow). Not via
# FPLAN_PATH: Coyote only sources that in the EN_PR=1 dynamic flow. Enabled by
# default for multi-decoder u55c builds, disable with -DOASIS_AUTO_FPLAN=OFF.
# Hooks passed via -DPOST_LINK_TCL=... are kept and run before this one.
# Must stay before validation_checks_hw(), which resolves the hook paths.
option(OASIS_AUTO_FPLAN "Auto-apply the bundled vFPGA floorplan (multi-decoder u55c)" ON)
if(OASIS_AUTO_FPLAN AND FDEV_NAME STREQUAL "u55c" AND N_DECODERS GREATER 1)
    list(APPEND POST_LINK_TCL "${CMAKE_SOURCE_DIR}/src/oasis_fplan.xdc")
    message(STATUS "OASIS: using vFPGA floorplan ${CMAKE_SOURCE_DIR}/src/oasis_fplan.xdc")
endif()

validation_checks_hw()

load_apps (
    VFPGA_C0_0 "src ${OASIS_CONFIG_DIR} ../parcore/libstf/hardware/src ../parcore/vhsnunzip/src ../parcore/hardware/src"
)

create_hw()
