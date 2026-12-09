# =============================================================================
# OASIS vFPGA floorplan
# =============================================================================
# Pins each ColumnChunkDecoder to a single SLR so that, in multi-decoder builds,
# the decoders stop scattering across SLR boundaries. Cross-SLR scatter was the
# dominant timing failure in the 5-decoder build (WNS -0.705 ns, 50k failing
# endpoints), driven by the credits/control nets and the per-decoder datapaths
# being routed across SLR boundaries.
#
# This file is PROCEDURAL Tcl (proc + if over get_cells), so it must be SOURCED
# with the linked design in memory - NOT added to the constraint set (constrs_1).
# The XDC constraint parser rejects proc/if/puts with [Designutils 20-1307] and
# silently creates no pblocks (the build-21 failure). Coyote's POST_LINK_TCL hook
# `source`s it right after every link_design (run_post_link_hooks in base.tcl). In
# our monolithic shell flow (en_pr=0) that is the shell_link stage in link.tcl, so
# the pblocks are baked into shell_linked.dcp before opt_design/place_design.
# hardware/CMakeLists.txt appends this file to POST_LINK_TCL by default for
# multi-decoder u55c builds. Do NOT wire it through FPLAN_PATH: Coyote only sources
# that in the EN_PR=1 dynamic flow, so an en_pr=0 build silently ignores it.
#
# NOTE: en_pr=0 builds never loaded this file before build-20 (only flow_dyn.tcl
# did), and build-21 loaded it via add_files where the XDC parser rejected every
# proc call - both silently ignored the floorplan. The decoder generate block is NAMED "gen_decoders" (see
# vfpga_top.svh), so the lookup below matches an explicit label instead of an
# auto-numbered genblkN that a renumber could silently skip.
#
# IMPORTANT - these clock-region ranges are valid SUBSETS of pblock_inst_shell
# (the reconfigurable shell+user region) but capacity (esp. 66 URAM/decoder) has
# NOT been validated against the device DB. Before trusting a long build:
#   1. open checkpoints/.../shell_placed_c0.dcp (or shell_routed_c0.dcp) in the
#      Vivado GUI,
#   2. source this file (or draw the pblocks), run `report_pblocks` / DRC and
#      confirm LUT/FF/BRAM/URAM fit in each region,
#   3. adjust the CLOCKREGION ranges below if a decoder does not fit.
# If place_design fails on capacity, enlarge the region or set IS_SOFT TRUE.
#
# pblock_inst_shell (reconfigurable shell+user) clock regions, and SLR mapping:
#   X0Y0:X5Y2  X0Y3:X3Y3              -> SLR0 (Y0..Y3)
#   X0Y4:X5Y5  X0Y6:X7Y10 (Y6,Y7)    -> SLR1 (Y4..Y7)
#   X0Y6:X7Y10 (Y8..Y10) X0Y11:X3Y11 -> SLR2 (Y8..Y11)
#
# Decoder -> SLR assignment (4-decoder build, spread to decongest, 1 / 1 / 2):
#   dec0 -> SLR0    dec1 -> SLR1    dec2, dec3 -> SLR2    (dec4 -> SLR1 if present)
# SLR1 (shell + HBM + CMAC) was the level-6 congestion hotspot in build-20 while
# SLR2 sat empty, so only one decoder stays in SLR1 and two fill SLR2.
#
# BOUNDARY LOCK (DONT_TOUCH) - the reason the pblocks alone were not enough in
# build-29 (WNS -3.196 ns, ~21k SLR-crossing failing paths): the four decoders are
# identical, so opt_design MERGED equivalent logic across decoder instances into a
# single shared cell parented under ONE decoder's hierarchy. A pblock only pins a
# decoder's OWN cells to its SLR. It cannot stop a cell that has been merged into
# another decoder's hierarchy from fanning back across the die. The build-29 worst
# path proved it: both endpoints in dec0 (SLR0), but the intermediate LUT2 sat in
# dec2 (SLR2) -> a double SLR crossing (0->2->2->0), 6.8 ns of pure route.
# Setting DONT_TOUCH on each inst_column_chunk_decoder preserves the instance
# BOUNDARY so opt_design can no longer share/merge logic between decoders. This is
# boundary-only: intra-decoder optimization is unaffected. It must be set here
# (after link_design, before opt_design) for opt_design to honor it.
# =============================================================================

# With a pblock name, the decoder joins that pblock (sharing its region) instead of getting its own.
proc oasis_pin_decoder {idx region {shared ""}} {
    global oasis_dec_pblock
    set dyn "inst_shell/inst_dynamic/inst_user_wrapper_0/inst_user_c0_0"
    # The decoders live in a NAMED generate block (vfpga_top.svh:
    # `for (...) begin : gen_decoders`), so Vivado names it deterministically
    # "gen_decoders" instead of an auto-numbered genblkN that shifts when other
    # generate blocks are added/removed. Match on that explicit label.
    # String decoders sit in gen_string, the others in gen_fixed (vfpga_top.svh)
    set cell [get_cells -quiet "$dyn/gen_decoders\[$idx\].gen_string.inst_column_chunk_decoder"]
    if {$cell eq ""} {
        set cell [get_cells -quiet "$dyn/gen_decoders\[$idx\].gen_fixed.inst_column_chunk_decoder"]
    }
    if {$cell eq ""} {
        puts "oasis_fplan: decoder $idx not present, skipping"
        return
    }
    set oasis_dec_pblock($idx) [expr {$shared eq "" ? "pblock_dec_$idx" : $shared}]
    set pb $oasis_dec_pblock($idx)
    if {$shared eq ""} { create_pblock $pb }
    add_cells_to_pblock [get_pblocks $pb] $cell
    if {$shared ne ""} {
        set_property DONT_TOUCH TRUE $cell
        puts "oasis_fplan: pinned decoder $idx -> $pb (shared, boundary locked)"
        return
    }
    resize_pblock [get_pblocks $pb] -add $region
    # SNAPPING_MODE lets Vivado legalize the region to valid tile boundaries.
    set_property SNAPPING_MODE ON [get_pblocks $pb]
    # IS_SOFT FALSE => hard containment (the point: keep the decoder in one SLR).
    # Flip to TRUE if capacity is too tight and placement fails.
    set_property IS_SOFT FALSE [get_pblocks $pb]
    # Lock the decoder BOUNDARY so opt_design cannot merge/share equivalent logic
    # between the (identical) decoder instances - the cross-decoder merge that put
    # dec0 logic into dec2's SLR and produced the build-29 double-SLR-crossing paths
    # (see header). Boundary-only: intra-decoder optimization still runs.
    set_property DONT_TOUCH TRUE $cell
    puts "oasis_fplan: pinned decoder $idx -> $region (boundary locked)"
}

# Decoder -> SLR assignment for the 4-decoder build (gen_decoders[0..3]): 1 / 1 / 2.
# SLR1 is the middle die that also carries the shell, HBM, and CMAC, and it was
# the level-6 congestion hotspot in build-20 (SLR2 sat empty at 1x1). So we keep
# only ONE decoder in SLR1 and fill the previously-empty, full-width SLR2 region
# with two. dec4 is retained as a harmless no-op (get_cells -quiet skips it) so
# this file still floorplans a 5-decoder build.
# Three decoders with a string decoder 1 (the default 3 / 2 string build) need their own
# layout. A string decoder (122k LUT) did not route in SLR1 left next to the CMAC/network
# module and 38k shell LUTs (build-71, 77% LUTs) nor in a three-row SLR2 half (build-71
# rerun, 77% LUTs, overlaps all inside the decoder). A fixed decoder in SLR1 left drew 60k LUTs
# of shell hub logic in with it (rerun 2, level-7 congestion), and keeping that logic out starved
# the shell (reruns 4-5). So SLR1 carries no decoder: decoders 1 and 2 share one pblock over all
# of SLR2 plus its unused top row, and the hub logic gets SLR1 left (see oasis_pin_hub). In
# placement-only trials on build-71's netlist, all SLR2-shared/split layouts stayed at placer
# congestion level 5 (rerun 2: level 7); pinning the hub cut TNS from -42.8k to -6.8k ns.
set oasis_dyn "inst_shell/inst_dynamic/inst_user_wrapper_0/inst_user_c0_0"
set oasis_num_decoders [llength [get_cells -quiet "$oasis_dyn/gen_decoders\[*\].gen_*.inst_column_chunk_decoder"]]
set oasis_dec1_string [llength [get_cells -quiet "$oasis_dyn/gen_decoders\[1\].gen_string.inst_column_chunk_decoder"]]
puts "oasis_fplan: $oasis_num_decoders decoders, decoder 1 string: $oasis_dec1_string"
oasis_pin_decoder 0 {CLOCKREGION_X0Y0:CLOCKREGION_X3Y3}    ;# SLR0 left
if {$oasis_num_decoders == 3 && $oasis_dec1_string} {
    oasis_pin_decoder 1 {CLOCKREGION_X0Y8:CLOCKREGION_X7Y10 CLOCKREGION_X0Y11:CLOCKREGION_X3Y11} ;# SLR2
    oasis_pin_decoder 2 {} pblock_dec_1                        ;# shares SLR2 with decoder 1
} else {
    oasis_pin_decoder 1 {CLOCKREGION_X0Y4:CLOCKREGION_X3Y7}    ;# SLR1 left
    oasis_pin_decoder 2 {CLOCKREGION_X0Y8:CLOCKREGION_X3Y10}   ;# SLR2 left
    oasis_pin_decoder 3 {CLOCKREGION_X4Y8:CLOCKREGION_X7Y10}   ;# SLR2 right
}

# =============================================================================
# StreamWriters -> their decoder's pblock
# =============================================================================
# Build-42's WNS (-0.639 ns) was gen_decoders[2] (pinned to SLR2) -> its
# StreamWriter's len_fifo BRAM in inst_output_writer, which is NOT covered by the
# decoder pblocks and placed with the shell - an SLR-crossing decoder->writer data
# path (the "unpinned stream writers" bucket from build-33). Each StreamWriter I is
# fed 1:1 by decoder I, so adding it to pblock_dec_I makes that path local. The
# writers are tiny (a len FIFO + control), so decoder-pblock capacity is unaffected.
# Their shell-facing side (sq/cq/data_out) crosses back through the dynamic-wrapper
# register slices, which tolerate the hop. The generate block is NAMED
# "gen_stream_writers" (output_writer.sv), and the genblk1 fallback covers checkpoints
# from before the rename.
proc oasis_pin_writer {idx} {
    set dyn "inst_shell/inst_dynamic/inst_user_wrapper_0/inst_user_c0_0"
    # Stream idx carries the decoder's values and, for a string decoder, its heap port
    set cell [get_cells -quiet "$dyn/inst_output_writer/gen_streams\[$idx\].gen_ports\[*\].inst_stream_writer"]
    global oasis_dec_pblock
    set pb [expr {[info exists oasis_dec_pblock($idx)] ? [get_pblocks -quiet $oasis_dec_pblock($idx)] : ""}]
    if {$cell eq "" || $pb eq ""} {
        puts "oasis_fplan: stream writer $idx (or its decoder) not present, skipping"
        return
    }
    add_cells_to_pblock $pb $cell
    # Same cross-instance-merge hazard as the decoders (build-29): the writers are
    # identical, so lock the instance boundary to keep shared logic from fanning
    # back across SLRs. Boundary-only, intra-writer optimization is unaffected.
    set_property DONT_TOUCH TRUE $cell
    puts "oasis_fplan: pinned stream writer $idx -> $pb (boundary locked)"
}

oasis_pin_writer 0
oasis_pin_writer 1
oasis_pin_writer 2
oasis_pin_writer 3

# Each decoder's RDMARead feeds only that decoder. Unpinned, all three spread over SLR1 left
# (build-71 rerun 2), including dec0's, whose decoder is in SLR0.
proc oasis_pin_rdma_read {idx} {
    set dyn "inst_shell/inst_dynamic/inst_user_wrapper_0/inst_user_c0_0"
    set cell [get_cells -quiet "$dyn/gen_decoders\[$idx\].inst_rdma_read"]
    global oasis_dec_pblock
    set pb [expr {[info exists oasis_dec_pblock($idx)] ? [get_pblocks -quiet $oasis_dec_pblock($idx)] : ""}]
    if {$cell eq "" || $pb eq ""} {
        puts "oasis_fplan: rdma read $idx (or its decoder) not present, skipping"
        return
    }
    add_cells_to_pblock $pb $cell
    set_property DONT_TOUCH TRUE $cell
    puts "oasis_fplan: pinned rdma read $idx -> $pb (boundary locked)"
}

oasis_pin_rdma_read 0
oasis_pin_rdma_read 1
oasis_pin_rdma_read 2
oasis_pin_rdma_read 3

# Coyote's credit modules, the bypass reader and the request arbiter/config talk to every decoder
# and to the shell's RDMA and host paths. With no decoder in SLR1 they get SLR1 left to themselves.
proc oasis_pin_hub {region} {
    set uw "inst_shell/inst_dynamic/inst_user_wrapper_0"
    set dyn "$uw/inst_user_c0_0"
    set cells [get_cells -quiet [list $uw/inst_remote_credits_wr_rdma $uw/inst_local_credits_host_wr \
        $uw/inst_remote_credits_rd $uw/inst_remote_resp_rd $uw/inst_local_credits_host_rd \
        $dyn/inst_rdma_read_bypass $dyn/inst_sq_wr_arbiter $dyn/inst_read_req_config]]
    if {[llength $cells] == 0} { puts "oasis_fplan: no hub cells, skipping"; return }
    create_pblock pblock_hub
    add_cells_to_pblock [get_pblocks pblock_hub] $cells
    resize_pblock [get_pblocks pblock_hub] -add $region
    set_property SNAPPING_MODE ON [get_pblocks pblock_hub]
    set_property IS_SOFT FALSE [get_pblocks pblock_hub]
    puts "oasis_fplan: pinned [llength $cells] hub cells -> $region"
}
if {$oasis_num_decoders == 3 && $oasis_dec1_string} {
    oasis_pin_hub {CLOCKREGION_X0Y4:CLOCKREGION_X3Y7}   ;# SLR1 left
}

# =============================================================================
# Config readback aggregation -> SLR1 (middle die)
# =============================================================================
# GlobalConfig's ReadConfigSplitter and each config's ConfigReadRegisterFile mux the
# AXI-Lite readback response from sources (info + profiling counters) that physically
# live inside EVERY decoder - i.e. across all three SLRs. Left unpinned, these
# aggregation points floated and the readback mux became a multi-SLR combinational cone:
# the build-31 WNS (-2.565 ns) path ran inst_config -> inst_column_chunk_decoder_config
# and crossed the die 3-4x in a single cycle (SLR0->1->2->0->1), 90% pure route.
#
# Pinning the aggregation logic to SLR1 - the MIDDLE die - anchors the mux endpoint so it
# stops chasing the decoders and turns every worst-case SLR0<->SLR2 crossing into a
# single-hop SLR0<->SLR1 / SLR2<->SLR1 crossing (~half the reach). The two cells are kept
# in one pblock so the inst_config -> inst_column_chunk_decoder_config link stays local.
#
# Region X4Y6:X7Y7 is the right side of SLR1 (rows Y6,Y7 are full width X0..X7 and are a
# valid subset of pblock_inst_shell). dec1 occupies the left side (X0Y4:X3Y7), so there is
# no column overlap. If SLR1 placement gets tight (shell + HBM + CMAC also live here),
# flip IS_SOFT to TRUE or widen the region.
proc oasis_pin_config {name cell_paths region} {
    set dyn "inst_shell/inst_dynamic/inst_user_wrapper_0/inst_user_c0_0"
    set cells {}
    foreach p $cell_paths {
        set c [get_cells -quiet "$dyn/$p"]
        if {$c eq ""} {
            puts "oasis_fplan: config cell $p not present, skipping"
        } else {
            lappend cells $c
        }
    }
    if {[llength $cells] == 0} {
        puts "oasis_fplan: no config cells present for pblock $name, skipping"
        return
    }
    create_pblock $name
    add_cells_to_pblock [get_pblocks $name] $cells
    resize_pblock [get_pblocks $name] -add $region
    set_property SNAPPING_MODE ON [get_pblocks $name]
    set_property IS_SOFT FALSE [get_pblocks $name]
    puts "oasis_fplan: pinned config {$cell_paths} -> $region"
}

# The decoder config sits in gen_string_config with string decoders and in gen_config without
oasis_pin_config pblock_config \
    {inst_config gen_string_config.inst_column_chunk_decoder_config gen_config.inst_column_chunk_decoder_config} \
    {CLOCKREGION_X4Y6:CLOCKREGION_X7Y7} ;# SLR1 right (middle die)

# =============================================================================
# Shell register slices facing the static region -> next to the static boundary
# =============================================================================
# shell_data_cc's inst_s0_* register arrays (xclk side) connect register to register to their
# counterparts in inst_static/inst_cnvrt_static, which are locked in SLR0 (X6Y3). Build-61 placed
# them next to it in X5Y2/X5Y3, build-62 moved them just over the SLR boundary into X5Y4/X5Y5, so
# every static <-> shell handshake crossed SLR0/SLR1 in one cycle (4.1 ns of route, ~4.5k failing
# paths after placement, WNS -0.949). Pin them to the shell slices right of the static boundary.
# The region is a subset of pblock_inst_shell (SLICE_X117Y180:SLICE_X175Y239 + CLOCKREGION X0Y0:X5Y2).
proc oasis_pin_shell_boundary {name region} {
    set cells [get_cells -quiet "inst_shell/inst_shell_data_cc/*inst_s0_*"]
    if {[llength $cells] == 0} {
        puts "oasis_fplan: no shell boundary register slices present, skipping"
        return
    }
    create_pblock $name
    add_cells_to_pblock [get_pblocks $name] $cells
    resize_pblock [get_pblocks $name] -add $region
    set_property SNAPPING_MODE ON [get_pblocks $name]
    set_property IS_SOFT FALSE [get_pblocks $name]
    puts "oasis_fplan: pinned [llength $cells] shell boundary register slices -> $region"
}

oasis_pin_shell_boundary pblock_shell_boundary {SLICE_X147Y120:SLICE_X175Y239} ;# SLR0 X5Y2 + shell part of X5Y3, ~45% FF

# =============================================================================
# Shell network stack -> SLR0 and SLR1 right, out of the decoder pblocks
# =============================================================================
# The decoder pblocks keep the decoders inside their regions but do not keep other logic out. In
# build-68 the placer put ~38k cells of the RoCE stack and nearly all of ip_handler into SLR1 left
# (pblock_dec_1), on top of the dictionary and run decoder (99.7k cells in the X1-X3 Y5-Y6 hotspot vs
# 75.6k in build-66), and route_design gave up with 10k node overlaps. Allowing all of SLR0 moved the
# congestion to SLR0 left (pblock_dec_0, 4 node overlaps left). So pin them to the right halves of SLR0
# and SLR1, where they fill ~65% of the LUTs and FFs together with the logic already placed there.
# inst_network_module stays free next to the CMAC (X0Y6/X0Y7).
# The regions are the SLR0-right and SLR1-right parts of pblock_inst_shell.
proc oasis_pin_network_stack {name cell_paths region} {
    set net "inst_shell/inst_network_top/inst_network_stack"
    set cells {}
    foreach p $cell_paths {
        set c [get_cells -quiet "$net/$p"]
        if {$c eq ""} {
            puts "oasis_fplan: network stack cell $p not present, skipping"
        } else {
            lappend cells $c
        }
    }
    if {[llength $cells] == 0} {
        puts "oasis_fplan: no network stack cells present, skipping"
        return
    }
    create_pblock $name
    add_cells_to_pblock [get_pblocks $name] $cells
    resize_pblock [get_pblocks $name] -add $region
    set_property SNAPPING_MODE ON [get_pblocks $name]
    set_property IS_SOFT FALSE [get_pblocks $name]
    puts "oasis_fplan: pinned network stack {$cell_paths} -> $region"
}

oasis_pin_network_stack pblock_network_stack \
    {inst_roce_stack ip_handler_inst mac_ip_encode_inst} \
    {CLOCKREGION_X4Y0:CLOCKREGION_X5Y2 SLICE_X117Y180:SLICE_X175Y239 SLICE_X176Y0:SLICE_X232Y59 CLOCKREGION_X4Y4:CLOCKREGION_X5Y5 CLOCKREGION_X4Y6:CLOCKREGION_X7Y7} ;# SLR0 right + SLR1 right
