from libstf_utils.configured_test_case import ConfiguredTestCase
from libstf_utils.fpga_configuration import MemConfig
from parcore_utils.fpga_configuration import ColumnChunkDecoderConfig

# The build-sim configuration this test expects. The OutputWriter harness needs an even number of
# streams, so: cmake .. -DENABLE_RDMA=OFF -DN_DECODERS=2 -DN_STRING_DECODERS=1
NUM_DECODERS = 2
NUM_STRING_DECODERS = 1


class VFPGATopConfigTest(ConfiguredTestCase):
    """
    Elaborates the Oasis vfpga_top and checks the decoder and output port layout it reports.
    """

    def configure(self):
        decoders = self.config.get_config(ColumnChunkDecoderConfig)
        mem = self.config.get_config(MemConfig)
        self.num_decoders = decoders.num_decoders
        self.num_string_decoders = decoders.num_string_decoders
        self.num_ports = mem.num_streams
        self.empty_stream_consumes_buffer = mem.empty_stream_consumes_buffer

    def test_decoder_layout(self):
        self.simulate_fpga()

        self.assertEqual(self.num_decoders, NUM_DECODERS)
        self.assertEqual(self.num_string_decoders, NUM_STRING_DECODERS)
        # One values port per decoder plus a heap port per string decoder
        self.assertEqual(self.num_ports, NUM_DECODERS + NUM_STRING_DECODERS)
        self.assertTrue(self.empty_stream_consumes_buffer)
