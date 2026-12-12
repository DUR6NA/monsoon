// IOCP backend of the event loop.
#ifdef _WIN32

#include "base/log.hpp"
#include "net/detail/loop_core.hpp"

namespace mn::net::detail {

namespace {
constexpr ULONG_PTR kWakeKey = 1;
constexpr ULONG kBatch = 128;
inline bool nt_success(ULONG_PTR status) { return static_cast<LONG>(status) >= 0; }
}  // namespace

int op_error(socket_t s, IocpOp& op) {
    if (nt_success(op.w.ov.Internal)) return 0;
    DWORD bytes = 0, flags = 0;
    if (::WSAGetOverlappedResult(s, op.ov(), &bytes, FALSE, &flags)) return 0;
    int e = ::WSAGetLastError();
    return e != 0 ? e : WSAECONNABORTED;
}

void LoopCore::platform_init() {
    iocp_ = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (!iocp_) {
        MN_ERROR("net", "CreateIoCompletionPort failed: {}", ::GetLastError());
        std::abort();  // the process cannot do any networking without it
    }
}

void LoopCore::platform_shutdown() {
    // Wait (bounded) for operations the kernel still owns so their OVERLAPPED
    // structures and buffers are released only after completion. If something
    // never completes we leak it rather than free memory the kernel may touch.
    auto deadline = Clock::now() + std::chrono::seconds(3);
    OVERLAPPED_ENTRY entries[kBatch];
    while (in_flight_ > 0 && Clock::now() < deadline) {
        ULONG n = 0;
        if (!::GetQueuedCompletionStatusEx(iocp_, entries, kBatch, &n, 100, FALSE)) continue;
        for (ULONG i = 0; i < n; ++i) {
            if (!entries[i].lpOverlapped) continue;
            auto* op = reinterpret_cast<IocpOp::Wrap*>(entries[i].lpOverlapped)->op;
            --in_flight_;
            auto keep = std::move(op->keep);
            keep.reset();
        }
    }
    if (in_flight_ > 0) MN_WARN("net", "event loop destroyed with {} I/O operations still pending", in_flight_);
    ::CloseHandle(iocp_);
    iocp_ = nullptr;
}

void LoopCore::wake() {
    if (iocp_) ::PostQueuedCompletionStatus(iocp_, 0, kWakeKey, nullptr);
}

Error LoopCore::associate(socket_t s) {
    if (!::CreateIoCompletionPort(reinterpret_cast<HANDLE>(s), iocp_, 0, 0))
        return socket_error(static_cast<int>(::GetLastError()), "CreateIoCompletionPort");
    // Completions always go through the port (so callbacks are never invoked
    // re-entrantly); skip signalling the handle's event, which nobody waits on.
    ::SetFileCompletionNotificationModes(reinterpret_cast<HANDLE>(s), FILE_SKIP_SET_EVENT_ON_HANDLE);
    return {};
}

void LoopCore::op_issued(IocpOp& op, IoObject& obj) {
    std::memset(&op.w.ov, 0, sizeof(op.w.ov));
    op.keep = obj.shared_from_this();
    ++in_flight_;
}

void LoopCore::op_failed(IocpOp& op) {
    --in_flight_;
    op.keep.reset();
}

void LoopCore::wait_and_dispatch(int timeout_ms) {
    OVERLAPPED_ENTRY entries[kBatch];
    ULONG n = 0;
    auto t0 = Clock::now();
    BOOL ok = ::GetQueuedCompletionStatusEx(iocp_, entries, kBatch, &n,
                                            timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms), FALSE);
    now_ = Clock::now();
    Counters::add(ctr.idle_us, static_cast<u64>(std::chrono::duration_cast<Micros>(now_ - t0).count()));
    if (!ok) return;  // timeout (WAIT_TIMEOUT) or spurious failure
    for (ULONG i = 0; i < n; ++i) {
        if (!entries[i].lpOverlapped) continue;  // wake-up packet
        auto* op = reinterpret_cast<IocpOp::Wrap*>(entries[i].lpOverlapped)->op;
        --in_flight_;
        std::shared_ptr<IoObject> keep = std::move(op->keep);
        if (!keep) continue;
        keep->on_complete(*op, entries[i].dwNumberOfBytesTransferred, nt_success(op->w.ov.Internal));
    }
}

}  // namespace mn::net::detail

#endif  // _WIN32
