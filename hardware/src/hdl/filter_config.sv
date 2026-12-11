`timescale 1ns / 1ps

import libstf::*;
import oasis::*;

`include "libstf_macros.svh"
`include "config_macros.svh"

/**
 * Queues one filter_conf_t per column chunk for the FilterStage of each decoder.
 *
 * Write registers per decoder: lo, hi and ctrl (the bits of filter_ctrl_t, bit 0 is emit). lo and hi
 * hold their value. A write to ctrl queues one entry of ctrl with the bounds as they stand, which
 * the FilterStage takes for the next column chunk of the decoder. The host writes exactly one entry
 * per column chunk configuration, before it, in the same order. A column chunk without filter gets
 * {emit}, which needs no bounds.
 *
 * Read registers: the ID, the number of decoders, the FIFO depth, the rows of the selection bitmap
 * (FILTER_SEL_ROWS) and the features (one bit per optional unit of the FilterStage, none so far).
 */
module FilterConfig #(
    parameter NUM_DECODERS
) (
    input logic clk,
    input logic rst_n,

    write_config_i.s write_config,
    read_config_i.s  read_config,

    ready_valid_i.m out[NUM_DECODERS] // #(filter_conf_t)
);

localparam NUM_WRITE_REGS = NUM_FILTER_CONFIG_WRITE_REGS;

`RESET_RESYNC // Reset pipelining

// -- Read -----------------------------------------------------------------------------------------
logic[AXIL_DATA_BITS - 1:0] values[NUM_FILTER_CONFIG_READ_REGS];

assign values[0] = FILTER_CONFIG_ID;
assign values[1] = NUM_DECODERS;
assign values[2] = MAX_NUM_ENQUEUED_FILTER_CONFS;
assign values[3] = FILTER_SEL_ROWS;
assign values[4] = '0;

ConfigReadRegisterFile #(
    .NUM_REGS(NUM_FILTER_CONFIG_READ_REGS)
) inst_read_regs (
    .clk(clk),
    .rst_n(reset_synced),

    .in(read_config),
    .values(values)
);

// -- Write ----------------------------------------------------------------------------------------
for (genvar I = 0; I < NUM_DECODERS; I++) begin
    data64_t lo, hi;
    ConfigWriteRegister #(I * NUM_WRITE_REGS + 0, data64_t) inst_lo_reg (clk, write_config, lo);
    ConfigWriteRegister #(I * NUM_WRITE_REGS + 1, data64_t) inst_hi_reg (clk, write_config, hi);

    // The entry of a ctrl write, like a ConfigWriteFIFO with the bounds next to the written value
    filter_conf_t conf;
    logic         conf_valid;

    assign conf.ctrl  = filter_ctrl_t'(write_config.data);
    assign conf.lo    = lo;
    assign conf.hi    = hi;
    assign conf_valid = write_config.valid && write_config.addr == I * NUM_WRITE_REGS + 2;

    ready_valid_i #(filter_conf_t) queued(clk, reset_synced);

    MehdiFIFO #(MAX_NUM_ENQUEUED_FILTER_CONFS, $bits(filter_conf_t)) inst_conf_fifo (
        .i_clk(clk),
        .i_rst_n(reset_synced),

        .i_data(conf),
        .i_valid(conf_valid),
        .i_ready(),

        .o_data(queued.data),
        .o_valid(queued.valid),
        .o_ready(queued.ready),

        .o_filling_level()
    );

    ReadyValidShiftRegister #(filter_conf_t, 1) inst_conf_reg (
        .clk(clk),
        .rst_n(reset_synced),

        .in(queued),
        .out(out[I])
    );
end

endmodule
