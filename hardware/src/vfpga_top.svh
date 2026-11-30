`timescale 1ns / 1ps

import oasis::*;
import oasis_config::*;
import parcore::*;

// -- Tie-off unused interfaces and signals --------------------------------------------------------
always_comb cq_rd.tie_off_s();

`ifdef EN_RDMA
always_comb rq_rd.tie_off_s();
always_comb rq_wr.tie_off_s();

for (genvar I = 0; I < N_STRM_AXI; I++) begin
    always_comb axis_host_recv[I].tie_off_s();
end

for (genvar I = 0; I < N_RDMA_AXI; I++) begin
    always_comb axis_rrsp_send[I].tie_off_m();
    always_comb axis_rrsp_recv[I].tie_off_s();
    always_comb axis_rreq_send[I].tie_off_m();
end

`ASSERT_ELAB(N_STRM_AXI == N_RDMA_AXI)
`endif

localparam NUM_STREAMS        = N_STRM_AXI;
localparam DATABEAT_SIZE      = AXI_DATA_BITS / 8;

localparam NUM_CONFIGS   = 4;
`ifdef EN_RDMA
localparam NUM_DECODERS  = NUM_STREAMS - 1;
`else
localparam NUM_DECODERS  = NUM_STREAMS;
`endif

// Every stream carries one output port, except that the string decoders 0 to
// NUM_STRING_DECODERS - 1 also write their string heap on a second port of their stream. So string
// decoder I writes ports 2I and 2I + 1, the other decoders and the bypass write port
// NUM_STRING_DECODERS + I. This matches parcore::ColumnChunkDecoder::values_stream.
localparam NUM_PORTS = NUM_STREAMS + NUM_STRING_DECODERS;

function automatic int values_port(int decoder);
    return decoder < NUM_STRING_DECODERS ? 2 * decoder : NUM_STRING_DECODERS + decoder;
endfunction

function automatic logic [0:NUM_STREAMS - 1][31:0] ports_per_stream();
    for (int S = 0; S < NUM_STREAMS; S++) begin
        ports_per_stream[S] = S < NUM_STRING_DECODERS ? 2 : 1;
    end
endfunction

`ASSERT_ELAB(NUM_STRING_DECODERS <= NUM_DECODERS)

// MemConfig write side needs NUM_PORTS+2 regs (buffers, flush, ctid), read side needs 4 (ID,
// num_streams, max_enqueued, empty_stream_consumes_buffer).
localparam MEM_CONFIG_NUM_REGS = (NUM_PORTS + 2 > 4) ? NUM_PORTS + 2 : 4;

// GenericConfig read side: The config ID register, the OutputWriter notify counter, and (with
// RDMA) the bypass StreamProfiler counters.
localparam NUM_BYPASS_PROFILE_REGS = 5;
`ifdef EN_RDMA
localparam NUM_GENERIC_READ_REGS   = 1 + NUM_BYPASS_PROFILE_REGS;
`else
localparam NUM_GENERIC_READ_REGS   = 1;
`endif
localparam GENERIC_CONFIG_NUM_REGS = NUM_GENERIC_READ_REGS + 1;

// -- Fix clock and reset names --------------------------------------------------------------------
logic clk;
logic rst_n;

assign clk   = aclk;
assign rst_n = aresetn;

// -- Configuration --------------------------------------------------------------------------------
write_config_i                       write_configs[NUM_CONFIGS](.*);
read_config_i                        read_configs [NUM_CONFIGS](.*);
mem_config_i                         mem_conf[NUM_PORTS](.*);
ready_valid_i #(read_req_t)          read_conf[NUM_STREAMS](.*);
logic [PID_BITS-1:0]                 read_ctid[NUM_STREAMS];
ready_valid_i #(column_chunk_conf_t) column_chunk_conf[NUM_DECODERS](.*);
// Sized 1 without string decoders, it is unused then
ready_valid_i #(vaddress_t)          heap_addrs[NUM_STRING_DECODERS > 0 ? NUM_STRING_DECODERS : 1](.*);
decoder_profile_i                    decoder_profiles[NUM_DECODERS]();

GlobalConfig #(
    .SYSTEM_ID(OASIS_SYSTEM_ID),
    .NUM_CONFIGS(NUM_CONFIGS),
    .ADDR_SPACE_SIZES({
        MEM_CONFIG_NUM_REGS,
        COLUMN_CHUNK_DECODER_READ_REGS(NUM_DECODERS),
        NUM_READ_REQ_CONFIG_REGS * NUM_STREAMS,
        GENERIC_CONFIG_NUM_REGS
    }),
    .READ_CONFIG_SKID_DEPTH(2)
) inst_config (
    .clk(clk),
    .rst_n(rst_n),

    .axi_ctrl(axi_ctrl),

    .write_configs(write_configs),
    .read_configs(read_configs)
);

// Software enqueues one buffer per output of a column chunk ahead of time, so a string chunk whose
// strings all fit inline has to consume its heap buffer although it writes no heap.
MemConfig #(
    .NUM_STREAMS(NUM_PORTS),
    .EMPTY_STREAM_CONSUMES_BUFFER(1)
) inst_mem_config (
    .clk(clk),
    .rst_n(rst_n),

    .write_config(write_configs[0]),
    .read_config(read_configs[0]),

    .out(mem_conf)
);

if (NUM_STRING_DECODERS > 0) begin : gen_string_config
    StringColumnChunkDecoderConfig #(
        .NUM_DECODERS(NUM_DECODERS),
        .NUM_STRING_DECODERS(NUM_STRING_DECODERS)
    ) inst_column_chunk_decoder_config (
        .clk(clk),
        .rst_n(rst_n),

        .write_config(write_configs[1]),
        .read_config(read_configs[1]),

        .out(column_chunk_conf),
        .heap_addrs(heap_addrs),

        .profile(decoder_profiles)
    );
end else begin : gen_config
    ColumnChunkDecoderConfig #(
        .NUM_DECODERS(NUM_DECODERS)
    ) inst_column_chunk_decoder_config (
        .clk(clk),
        .rst_n(rst_n),

        .write_config(write_configs[1]),
        .read_config(read_configs[1]),

        .out(column_chunk_conf),

        .profile(decoder_profiles)
    );
end

ReadReqConfig #(
    .NUM_STREAMS(NUM_STREAMS)
) inst_read_req_config (
    .clk(clk),
    .rst_n(rst_n),

    .write_config(write_configs[2]),
    .read_config(read_configs[2]),

    .out(read_conf),
    .ctid(read_ctid)
);

logic[AXIL_DATA_BITS - 1:0] generic_read_regs[NUM_GENERIC_READ_REGS];
logic[AXIL_DATA_BITS - 1:0] generic_write_regs[1];

GenericConfig #(
    .NUM_READ_REGISTERS(NUM_GENERIC_READ_REGS),
    .NUM_WRITE_REGISTERS(1) // GenericConfig requires at least one write register, it is unused
) inst_generic_config (
    .clk(clk),
    .rst_n(rst_n),

    .write_config(write_configs[3]),
    .read_config(read_configs[3]),

    .in(generic_read_regs),
    .out(generic_write_regs)
);

// -- Arbiter the read send queue ------------------------------------------------------------------
metaIntf #(.STYPE(req_t)) sq_rd_strm [NUM_STREAMS](.aclk(clk), .aresetn(rst_n));

MetaIntfArbiter #(
    .N_INTERFACES(NUM_STREAMS),
    .STYPE(req_t)
) inst_sq_wr_arbiter (
    .clk(clk),
    .rst_n(rst_n),

    .intf_in(sq_rd_strm),
    .intf_out(sq_rd)
);

// -- Data path ------------------------------------------------------------------------------------
AXI4S axi_out[NUM_PORTS](.aclk(clk), .aresetn(rst_n));
for (genvar I = 0; I < NUM_DECODERS; I++) begin : gen_decoders
    AXI4S axi_in (.aclk(aclk), .aresetn(aresetn));
    ndata_i #(data8_t, DATABEAT_SIZE) decoder_in(.*);
    ndata_i #(data8_t, DATABEAT_SIZE) out(.*);

`ifdef EN_RDMA
    // AXI4SR to AXI4S
    `AXIS_ASSIGN(axis_rreq_recv[I], axi_in)

    RDMARead #(
        .AXI_STRM_ID(I),
        .DATABEAT_SIZE(DATABEAT_SIZE)
    ) inst_rdma_read (
        .clk(clk),
        .rst_n(rst_n),

        .conf(read_conf[I]),
        .ctid(read_ctid[I]),

        .sq_rd(sq_rd_strm[I]),

        .in(axi_in),
        .out(decoder_in)
    );
`else
    // AXI4SR to AXI4S
    `AXIS_ASSIGN(axis_host_recv[I], axi_in)

    LocalRead #(
        .AXI_STRM_ID(I),
        .DATABEAT_SIZE(DATABEAT_SIZE)
    ) inst_local_read (
        .clk(clk),
        .rst_n(rst_n),

        .conf(read_conf[I]),
        .sq_rd(sq_rd_strm[I]),

        .in(axi_in),
        .out(decoder_in)
    );
`endif

    // The decoder and the configuration are pinned to different pblocks, mostly in different SLRs.
    // This register stage is not pinned, so the placer can put it between them.
    decoder_profile_i decoder_profile();

    always_ff @(posedge clk) begin
        if (!rst_n) begin
            decoder_profiles[I].counters <= 'X;
            decoder_profile.stop         <= 1'b0;
        end else begin
            decoder_profiles[I].counters <= decoder_profile.counters;
            decoder_profile.stop         <= decoder_profiles[I].stop;
        end
    end

    if (I < NUM_STRING_DECODERS) begin : gen_string
        ndata_i #(data8_t, DATABEAT_SIZE) heap_out(.*);

        StringColumnChunkDecoder #(
            .DATABEAT_SIZE(DATABEAT_SIZE)
        ) inst_column_chunk_decoder (
            .clk(clk),
            .rst_n(rst_n),

            .conf(column_chunk_conf[I]),
            .heap_addr(heap_addrs[I]),

            .in(decoder_in),
            .out(out),
            .heap_out(heap_out),

            .profile(decoder_profile)
        );

        NDataToAXI #(data8_t, DATABEAT_SIZE) inst_heap_to_axi (
            .clk(clk),
            .rst_n(rst_n),

            .in(heap_out),
            .out(axi_out[values_port(I) + 1])
        );
    end else begin : gen_fixed
        ColumnChunkDecoder #(
            .DATABEAT_SIZE(DATABEAT_SIZE)
        ) inst_column_chunk_decoder (
            .clk(clk),
            .rst_n(rst_n),

            .conf(column_chunk_conf[I]),

            .in(decoder_in),
            .out(out),

            .profile(decoder_profile)
        );
    end

    NDataToAXI #(data8_t, DATABEAT_SIZE) inst_ndata_to_axi (
        .clk(clk),
        .rst_n(rst_n),

        .in(out),
        .out(axi_out[values_port(I)])
    );
end : gen_decoders

// -- RDMA bypass stream (last stream slot, no decoder) --------------------------------------------
`ifdef EN_RDMA
localparam BYPASS_ID   = NUM_STREAMS - 1;
localparam BYPASS_PORT = NUM_PORTS - 1;

AXI4S axi_in (.aclk(aclk), .aresetn(aresetn));
ndata_i #(data8_t, DATABEAT_SIZE) bypass_ndata();

// AXI4SR to AXI4S
`AXIS_ASSIGN(axis_rreq_recv[BYPASS_ID], axi_in)

RDMARead #(
    .AXI_STRM_ID(BYPASS_ID),
    .DATABEAT_SIZE(DATABEAT_SIZE)
) inst_rdma_read_bypass (
    .clk(clk),
    .rst_n(rst_n),

    .conf(read_conf[BYPASS_ID]),
    .ctid(read_ctid[BYPASS_ID]),

    .sq_rd(sq_rd_strm[BYPASS_ID]),

    .in(axi_in),
    .out(bypass_ndata)
);

NDataToAXI #(data8_t, DATABEAT_SIZE) inst_ndata_to_axi_bypass (
    .clk(clk),
    .rst_n(rst_n),

    .in(bypass_ndata),
    .out(axi_out[BYPASS_PORT])
);

// -- Bypass stream profiling ----------------------------------------------------------------------
stream_profile_i bypass_profile();

StreamProfiler #(
    .OUT_REG_LEVELS(3)
) inst_bypass_profiler (
    .clk(clk),
    .rst_n(rst_n),

    .last (bypass_ndata.last),
    .valid(bypass_ndata.valid),
    .ready(bypass_ndata.ready),

    .profile(bypass_profile)
);

assign generic_read_regs[1] = bypass_profile.counters.handshakes_cycles;
assign generic_read_regs[2] = bypass_profile.counters.starved_cycles;
assign generic_read_regs[3] = bypass_profile.counters.stalled_cycles;
assign generic_read_regs[4] = bypass_profile.counters.idle_cycles;
assign generic_read_regs[5] = bypass_profile.counters.last_handshakes;

assign bypass_profile.stop = read_configs[3].read_valid && read_configs[3].read_ready &&
                             read_configs[3].read_addr == NUM_GENERIC_READ_REGS;
`endif

// -- Output writer --------------------------------------------------------------------------------
data64_t notify_count;

OutputWriter #(
    .PORTS_PER_STREAM(ports_per_stream())
) inst_output_writer (
    .clk(clk),
    .rst_n(rst_n),

    .sq_wr(sq_wr),
    .cq_wr(cq_wr),
    .notify(notify),

    .mem_config(mem_conf),

    .data_in(axi_out),
    .data_out(axis_host_send),

    .notify_count(notify_count)
);

assign generic_read_regs[0] = notify_count;
