#include "oasis/operator.hpp"

#include "oasis/configuration.hpp"
#include "oasis/oasis_context.hpp"
#include "parcore/configuration.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <sstream>
#include <stdexcept>

namespace oasis {

void RDMASourceOperator::apply(libstf::stream_t stream, OasisContext &ctx) {
    ctx.config<ReadReqConfig>()->enqueue_read(stream, offset_, size_);
}

void RDMASourceOperator::print(std::ostream &os) const {
    os << "RDMASource(offset=" << offset_ << ", size=" << size_ << ")";
}

void LocalSourceOperator::apply(libstf::stream_t stream, OasisContext &ctx) {
    if (ctx.isRDMAEnabled()) {
        throw std::runtime_error("LocalSourceOperator cannot be used when RDMA is enabled");
    }

    // Coyote needs a 64B-aligned source address or it emits databeats with a broken keep signal.
    const auto &buffer = input_buffer_;
    assert((reinterpret_cast<uintptr_t>(buffer->ptr) % 64) == 0);
    ctx.tlb_manager()->ensure_tlb_mapping(buffer->ptr, buffer->capacity);

    ctx.config<ReadReqConfig>()->enqueue_read(stream, reinterpret_cast<uintptr_t>(buffer->ptr),
                                              buffer->size);
}

void LocalSourceOperator::print(std::ostream &os) const {
    os << "LocalSource(ptr=" << input_buffer_->ptr << ", size=" << input_buffer_->size << ")";
}

std::ostream &operator<<(std::ostream &os, const FilterSpec &spec) {
    os << "Filter(";
    if (spec.compare) {
        os << (spec.negate ? "not " : "") << "[" << spec.lo << ", " << spec.hi << "]";
    } else {
        os << "all";
    }
    if (spec.load_sel) {
        os << ", load_sel";
    }
    if (spec.store_sel) {
        os << ", store_sel";
    }
    os << (spec.emit ? ", emit" : ", no emit");
    if (spec.exit_type) {
        os << ", exit " << *spec.exit_type;
    }
    os << ")";
    return os;
}

// Clamps the interval of the spec to INT32. Exact for values that are all INT32: an interval
// without any of them passes none, or all with negate.
static void clamp_to_int32(FilterSpec &filter) {
    const int64_t min = std::numeric_limits<int32_t>::min();
    const int64_t max = std::numeric_limits<int32_t>::max();
    if (filter.lo > max || filter.hi < min) {
        filter.lo     = filter.negate ? min : 1;
        filter.hi     = filter.negate ? max : 0;
        filter.negate = false;
    } else {
        filter.lo = std::max(filter.lo, min);
        filter.hi = std::min(filter.hi, max);
    }
}

void DecodeColumnChunkOperator::apply(libstf::stream_t stream, OasisContext &ctx) {
    if (defer_dict_decoding_ && !filter_.is_passthrough()) {
        throw std::runtime_error(
            "The flow filters a column chunk with deferred dictionary decoding");
    }
    if (filter_.compare && !FilterSpec::can_compare(logical_type_)) {
        std::ostringstream msg;
        msg << "FilterStage cannot compare values of type " << logical_type_;
        throw std::runtime_error(msg.str());
    }

    // With a FilterStage a chunk of 8 or 16 bit values leaves the decoder as 32 bit lanes, which
    // the stage narrows at its exit. Without one the decoder narrows.
    auto filter       = filter_;
    auto decoder_type = logical_type_;
    if (ctx.has_filter_config() && !defer_dict_decoding_ &&
        (logical_type_ == libstf::type_t::INT16_T || logical_type_ == libstf::type_t::BYTE_T)) {
        filter.exit_type = logical_type_;
        decoder_type     = libstf::type_t::INT32_T;
    }
    if (filter.compare && decoder_type == libstf::type_t::INT32_T) {
        clamp_to_int32(filter);
    }

    // The filter conf goes first: the hardware holds the chunk back until it has one.
    if (ctx.has_filter_config()) {
        ctx.config<FilterConfig>()->enqueue(stream, filter);
    } else if (!filter.is_passthrough()) {
        throw std::runtime_error(
            "Hardware design on device has no FilterConfig, but the flow filters a column chunk");
    }

    auto config = ctx.config<parcore::ColumnChunkDecoderConfig>();
    config->enqueue_column_chunk(stream, compression_, num_values_, type_, is_required_,
                                 decoder_type, defer_dict_decoding_);
}

void DecodeColumnChunkOperator::print(std::ostream &os) const {
    os << "DecodeColumnChunk(compression=" << compression_ << ", num_values=" << num_values_
       << ", type=" << type_ << ", is_required=" << is_required_
       << ", logical_type=" << logical_type_ << ", defer_dict_decoding=" << defer_dict_decoding_
       << ", filter=" << filter_ << ")";
}

void LocalSinkOperator::apply(libstf::stream_t stream, OasisContext &ctx) {
    for (const auto &buffer : buffers_) {
        ctx.enqueue_output_buffer(stream, *buffer);
    }
}

void LocalSinkOperator::print(std::ostream &os) const {
    size_t bytes = 0;
    for (const auto &buffer : buffers_) {
        bytes += buffer->size;
    }
    os << "HostBufferSink(tag=" << tag_ << ", buffers=" << buffers_.size() << ", size=" << bytes
       << ")";
}

} // namespace oasis
