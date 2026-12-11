#pragma once

#include "coyote/cThread.hpp"
#include "libstf/buffer.hpp"
#include "libstf/configuration.hpp"
#include "libstf/memory_pool.hpp"
#include "libstf/tlb_manager.hpp"
#include "oasis/scheduler.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace oasis {

class OasisContext {
public:
    OasisContext(const OasisContext &) = delete;
    OasisContext &operator=(const OasisContext &) = delete;
    OasisContext(OasisContext &&) = delete;
    OasisContext &operator=(OasisContext &&) = delete;

    static void init(std::shared_ptr<libstf::MemoryPool> memory_pool);
    static void shutdown();
    static OasisContext &ctx();

    std::shared_ptr<libstf::MemoryPool> memory_pool();
    std::shared_ptr<coyote::cThread> cthread();
    std::shared_ptr<libstf::TLBManager> tlb_manager();

    Scheduler &scheduler();

    /**
     * Allocates an output buffer the hardware decoder can write into. `size` is the exact decoded
     * size the buffer reports. Its capacity is rounded up to the next multiple of
     * BYTES_PER_FPGA_TRANSFER (the hardware enqueue path requires a non-zero multiple). Throws if
     * the allocation fails.
     */
    std::shared_ptr<libstf::Buffer> allocate_output_buffer(size_t size);

    /**
     * Maps the buffer into the hardware TLB and enqueues it to the output writer for `stream`.
     */
    void enqueue_output_buffer(libstf::stream_t stream, libstf::Buffer &buffer);

    /**
     * Routes a hardware interrupt to the scheduler.
     */
    void handle_interrupt(int value);

    template <typename T>
    std::shared_ptr<T> config() {
        return global_config_.get_config<T>();
    }

    template <typename T>
    bool has_config() {
        return global_config_.has_config(T::ID);
    }

    bool isRDMAEnabled() const { return rdma_enabled_; }

    /**
     * Whether the hardware has a FilterStage per decoder (FilterConfig). Without it the flows can
     * only pass every value through.
     */
    bool has_filter_config() const { return has_filter_config_; }

    /**
     * Rows of the selection bitmap of a FilterStage, 0 without FilterConfig. A row group with more
     * rows cannot carry its selection across its columns in hardware.
     */
    size_t filter_sel_rows() const { return filter_sel_rows_; }

    /**
     * Whether an output stream without data takes its output buffer. The scheduler enqueues one
     * buffer per flow, so a flow that produces no bytes (a filtered chunk without passing values)
     * needs this to keep the buffers of the hardware and the software in step.
     */
    bool empty_stream_consumes_buffer() const { return mem_config_->empty_stream_consumes_buffer(); }

    /**
     * Establishes one RDMA queue pair (i.e. one cThread) per hardware read-request stream with the
     * remote server, and configures each stream's ctid and remote-region base vaddr (only known
     * once its queue pair has been exchanged). A queue pair per stream keeps each stream's
     * in-flight reads within the per-QP outstanding-read budget the server NIC grants
     * (max_dest_rd_atomic), which all streams would otherwise overrun through a single shared QP.
     */
    void initRDMA(const std::string &server, uint16_t port);

    int device_id() const { return device_id_; }
    int vfpga_id() const { return vfpga_id_; }

    /**
     * Cold-start prefetch coordination, shared across all OASIS scans on this device. Each scan
     * registers (at schedule time) a number of yields it wants performed -- roughly one per
     * prospective worker -- so that during cold start a worker that has primed its in-flight queue
     * steps aside, letting other workers get the CPU to issue their own submissions and fill the
     * hardware pipeline breadth-first before anyone starts draining.
     *
     * try_consume_yield atomically takes one yield from the budget, returning true if one was
     * available. The budget is consumed only by yields that actually happen, so unstarted workers
     * simply leave budget unused -- no reconciliation, and yielding is self-limiting (the total
     * number of yields is capped at the registered budget, so workers can never yield forever).
     */
    void add_yield_budget(std::size_t count) {
        yield_budget_.fetch_add(count, std::memory_order_relaxed);
    }
    bool try_consume_yield() {
        std::size_t budget = yield_budget_.load(std::memory_order_acquire);
        while (budget > 0) {
            if (yield_budget_.compare_exchange_weak(budget, budget - 1, std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

private:
    static OasisContext *instance_;
    static std::once_flag init_flag_;

    int device_id_;
    int vfpga_id_;

    std::shared_ptr<libstf::MemoryPool> memory_pool_;
    std::shared_ptr<coyote::cThread> cthread_;
    libstf::GlobalConfig global_config_;
    std::shared_ptr<libstf::TLBManager> tlb_manager_;
    std::shared_ptr<libstf::MemConfig> mem_config_;

    bool rdma_enabled_;
    bool has_filter_config_ = false;
    size_t filter_sel_rows_ = 0;
    std::vector<std::shared_ptr<coyote::cThread>> rdma_cthreads_;

    std::unique_ptr<Scheduler> scheduler_;

    // Cross-scan budget of cold-start yields still to be performed.
    std::atomic<std::size_t> yield_budget_ {0};

    explicit OasisContext(std::shared_ptr<libstf::MemoryPool> memory_pool);
    ~OasisContext();
};

} // namespace oasis
