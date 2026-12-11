`timescale 1ns / 1ps

`include "libstf_macros.svh"

/**
 * The filter of one decoder: compares the values of a column chunk against an interval, carries the
 * selection of the row group across its column chunks, removes the unselected values before the
 * output writer and narrows the rest to the type of the host. One filter_conf_t per column chunk,
 * in the order of the chunks, says what to do (see filter_ctrl_t in the oasis package). The output
 * of a chunk is its selected values as a dense byte stream that ends with last, or a beat with keep
 * 0 and last when no value is selected.
 *
 *   in -> FilterCompare -> FilterSelect -> FilterCompact -> TypedNDataCast -> out
 *
 * The stage holds a chunk back until its conf is there, like the decoder with its column chunk
 * conf, and takes the next conf only after the last beat of the chunk has entered. The
 * FilterCompare works on the beat at the input and the FilterSelect registers its pass bits and the
 * selection flags with it, so the bounds and the flags stay with the chunk they belong to. That
 * costs one idle cycle per chunk.
 *
 * The stage selects 32 bit lanes, so a column of 8 or 16 bit values enters as INT32_T and the
 * TypedNDataCast keeps the low bytes of its selected values (exit_typ of the conf). The conf of a
 * chunk is released before its values reach the cast, so a FIFO carries the exit type of every
 * chunk in flight. The stage takes a conf only when this FIFO has room.
 */
module FilterStage
    import libstf::*;
    import oasis::*;
#(
    parameter DATABEAT_SIZE
) (
    input logic clk,
    input logic rst_n,

    ready_valid_i.s conf, // #(filter_conf_t)

    typed_ndata_i.s in, // #(DATABEAT_SIZE)
    ndata_i.m out       // #(data8_t, DATABEAT_SIZE)
);

// -- Chunk configuration --------------------------------------------------------------------------
// conf_q holds the conf of the chunk in flight from its first beat till its last beat has entered.
filter_conf_t conf_in, conf_q;
logic         conf_valid;
logic         exit_ready; // The exit type FIFO has room for the type of the next chunk

typed_ndata_i #(DATABEAT_SIZE) select_in(clk, rst_n);
typed_ndata_i #(DATABEAT_SIZE) select_out(clk, rst_n);

assign conf_in    = conf.data;
assign conf.ready = !conf_valid && exit_ready;

always_ff @(posedge clk) begin
    if (rst_n == 1'b0) begin
        conf_q     <= 'X;
        conf_valid <= 1'b0;
    end else begin
        if (!conf_valid) begin
            if (conf.valid && exit_ready) begin
                conf_q     <= conf_in;
                conf_valid <= 1'b1;
            end
        end else begin
            if (in.valid && in.ready && in.last) begin
                conf_valid <= 1'b0;
            end
        end
    end
end

assign select_in.data  = in.data;
assign select_in.keep  = in.keep;
assign select_in.typ   = in.typ;
assign select_in.last  = in.last;
assign select_in.valid = in.valid && conf_valid;
assign in.ready        = select_in.ready && conf_valid;

// -- Compare --------------------------------------------------------------------------------------
logic[DATABEAT_SIZE / 4 - 1:0] pass;

FilterCompare #(
    .DATABEAT_SIZE(DATABEAT_SIZE)
) inst_compare (
    .clk(clk),
    .rst_n(rst_n),

    .conf(conf_q),

    .data(in.data),
    .keep(in.keep),
    .typ(in.typ),
    .valid(select_in.valid),
    .pass(pass)
);

// -- Select ---------------------------------------------------------------------------------------
logic[DATABEAT_SIZE / 4 - 1:0] select;

FilterSelect #(
    .DATABEAT_SIZE(DATABEAT_SIZE),
    .SEL_ROWS(FILTER_SEL_ROWS)
) inst_select (
    .clk(clk),
    .rst_n(rst_n),

    .load_sel(conf_q.ctrl.load_sel),
    .store_sel(conf_q.ctrl.store_sel),
    .emit(conf_q.ctrl.emit),

    .pass(pass),

    .in(select_in),
    .out(select_out),
    .select(select)
);

// -- Compact --------------------------------------------------------------------------------------
ndata_i #(data8_t, DATABEAT_SIZE) compacted(clk, rst_n);

FilterCompact #(
    .DATABEAT_SIZE(DATABEAT_SIZE)
) inst_compact (
    .clk(clk),
    .rst_n(rst_n),

    .select(select),

    .in(select_out),
    .out(compacted)
);

// -- Exit type ------------------------------------------------------------------------------------
// One entry per chunk, written with its conf. The cast takes the entry of a chunk before its first
// beat and holds it until its last beat. A full FIFO only delays the next conf.
localparam EXIT_FIFO_DEPTH = 16; // More than the chunks between the conf and the cast

logic[$bits(filter_exit_t) - 1:0] exit_typ;
ready_valid_i #(type_t)           exit_type(clk, rst_n);

MehdiFIFO #(
    .DEPTH(EXIT_FIFO_DEPTH),
    .WIDTH($bits(filter_exit_t)),
    .STYLE("distributed")
) inst_exit_fifo (
    .i_clk(clk),
    .i_rst_n(rst_n),

    .i_data(conf_in.ctrl.exit_typ),
    .i_valid(conf.valid && !conf_valid),
    .i_ready(exit_ready),

    .o_data(exit_typ),
    .o_valid(exit_type.valid),
    .o_ready(exit_type.ready),

    .o_filling_level()
);

always_comb begin
    case (filter_exit_t'(exit_typ))
        FILTER_EXIT_INT16: exit_type.data = INT16_T;
        FILTER_EXIT_BYTE:  exit_type.data = BYTE_T;
        default:           exit_type.data = INT32_T;
    endcase
end

// -- Cast -----------------------------------------------------------------------------------------
// The compacted stream is 32 bit lanes whatever the type of the chunk, so the cast gets it as
// INT32_T: it passes a chunk that leaves in its lanes through unchanged and narrows the others. The
// FilterCompact gives the dense input the narrowing requires.
typed_ndata_i #(DATABEAT_SIZE) cast_in(clk, rst_n);
typed_ndata_i #(DATABEAT_SIZE) cast_out(clk, rst_n);

`DATA_ASSIGN(compacted, cast_in)
assign cast_in.typ = INT32_T;

TypedNDataCast #(
    .DATABEAT_SIZE(DATABEAT_SIZE)
) inst_cast (
    .clk(clk),
    .rst_n(rst_n),

    .out_type(exit_type),

    .in(cast_in),
    .out(cast_out)
);

`DATA_ASSIGN(cast_out, out) // Discard typed

endmodule
