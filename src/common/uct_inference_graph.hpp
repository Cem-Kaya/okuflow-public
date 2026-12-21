#pragma once

#include "uct_tensorrt_failures.hpp"
#include <cuda_runtime.h>
#include <atomic>
#include <cstddef>
#include <type_traits>

namespace okuflow::uct::detail {

// Owned by one warmed TensorRT context. Record the inference only: pixel
// addressing, rectification, valid widths, decoding, readback and the slot
// completion event still run for each submission. No input is cached.
class InferenceGraph final {
public:
    // The rejection latch belongs to the session. A new execution context
    // must not repeatedly trip the same capture error while OCR recovers.
    explicit InferenceGraph(std::atomic<bool>& rejected) : rejected_(rejected) {}
    bool Ready() const { return executable_ && !Rejected(); }
    bool Rejected() const { return rejected_.load(std::memory_order_relaxed); }
    void Reject() { rejected_.store(true, std::memory_order_relaxed); }
    InferenceGraph(const InferenceGraph&) = delete;
    InferenceGraph& operator=(const InferenceGraph&) = delete;
    ~InferenceGraph() {
        if (executable_) cudaGraphExecDestroy(executable_);
        if (graph_) cudaGraphDestroy(graph_);
    }

    // Called before rebinding a drained network. Capture is never reused
    // across a context, shape, allocation or device transition.
    void Reset() {
        if (executable_) {
            Check(cudaGraphExecDestroy(executable_));
            executable_=nullptr;
        }
        DiscardGraph();
        warm_=false;
    }
    enum class Action { Enqueue, Capture, Replay };

    template<class Enqueue>
    Action Run(cudaStream_t stream, bool eligible, Enqueue enqueue) {
        static_assert(std::is_nothrow_invocable_r_v<bool, Enqueue>);
        if (eligible && warm_ && !refused_ && !Rejected()) {
            try {
                const bool replay = executable_ != nullptr;
                if (replay || Capture(stream, enqueue)) {
                    Check(cudaGraphLaunch(executable_, stream));
                    return replay ? Action::Replay : Action::Capture;
                }
            } catch (...) {
                Reject();
                throw; // Retire this stream. Never retry an uncertain call.
            }
        }
        if (!enqueue()) throw TensorRtApiFailure("TensorRT OCR enqueue failed.");
        warm_=true;
        return Action::Enqueue;
    }

private:
    std::atomic<bool>& rejected_;
    cudaGraph_t graph_{};
    cudaGraphExec_t executable_{};
    bool warm_{}, refused_{};
    static void Check(cudaError_t status) {
        if (status!=cudaSuccess) throw CudaFailure(cudaGetErrorString(status));
    }
    void DiscardGraph() {
        if (!graph_) return;
        Check(cudaGraphDestroy(graph_));
        graph_=nullptr;
    }
    template<class Enqueue>
    bool Capture(cudaStream_t stream, Enqueue enqueue) {
        std::size_t free{}, total{};
        Check(cudaMemGetInfo(&free,&total));
        if (free < 512ull*1024*1024) {
            refused_=true;
            return false;
        }
        Check(cudaStreamBeginCapture(stream,cudaStreamCaptureModeThreadLocal));
        const bool recorded=enqueue();
        // End the capture even on a TensorRT API failure. Neither launch
        // nor retry an unknown result on a potentially faulted stream.
        Check(cudaStreamEndCapture(stream,&graph_));
        if (!recorded || !graph_) throw TensorRtApiFailure("TensorRT OCR graph capture failed.");
        std::size_t nodes{};
        Check(cudaGraphGetNodes(graph_,nullptr,&nodes));
        if (nodes==0 || nodes>8192) {
            DiscardGraph();
            refused_=true;
            return false;
        }
        Check(cudaGraphInstantiateWithFlags(&executable_,graph_,0));
        DiscardGraph();
        return true;
    }
};

} // namespace okuflow::uct::detail
