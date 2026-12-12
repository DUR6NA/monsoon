// TLS client over the system OpenSSL, loaded at runtime with dlopen. We
// declare the handful of prototypes we need ourselves; there is no build or
// link dependency on OpenSSL. Supports OpenSSL 3.x and 1.1.x.
#ifdef __linux__

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>

#include <climits>
#include <cstdint>
#include <mutex>

#include "net/detail/platform.hpp"
#include "net/tls.hpp"

namespace mn::net {

namespace {

// Constants from the OpenSSL headers (stable ABI values).
constexpr int kSslErrorNone = 0;
constexpr int kSslErrorSsl = 1;
constexpr int kSslErrorWantRead = 2;
constexpr int kSslErrorWantWrite = 3;
constexpr int kSslErrorSyscall = 5;
constexpr int kSslErrorZeroReturn = 6;
constexpr int kSslVerifyNone = 0;
constexpr int kSslVerifyPeer = 1;
constexpr int kSslCtrlSetTlsextHostname = 55;
constexpr int kSslCtrlSetMinProtoVersion = 123;
constexpr long kTls12Version = 0x0303;
constexpr long kTlsextNametypeHostName = 0;
constexpr std::uint64_t kSslOpIgnoreUnexpectedEof = std::uint64_t{1} << 7;  // OpenSSL 3.0+
constexpr long kX509VOk = 0;

struct Lib {
    void* ssl_handle = nullptr;
    void* crypto_handle = nullptr;
    std::string error;
    unsigned long version = 0;
    void* ctx = nullptr;

    const void* (*TLS_client_method)() = nullptr;
    void* (*SSL_CTX_new)(const void*) = nullptr;
    int (*SSL_CTX_set_default_verify_paths)(void*) = nullptr;
    int (*SSL_CTX_load_verify_locations)(void*, const char*, const char*) = nullptr;
    long (*SSL_CTX_ctrl)(void*, int, long, void*) = nullptr;
    std::uint64_t (*SSL_CTX_set_options)(void*, std::uint64_t) = nullptr;
    void* (*SSL_new)(void*) = nullptr;
    void (*SSL_free)(void*) = nullptr;
    int (*SSL_set_fd)(void*, int) = nullptr;
    long (*SSL_ctrl)(void*, int, long, void*) = nullptr;
    int (*SSL_set1_host)(void*, const char*) = nullptr;
    void* (*SSL_get0_param)(void*) = nullptr;
    void (*SSL_set_verify)(void*, int, void*) = nullptr;
    int (*SSL_connect)(void*) = nullptr;
    int (*SSL_read)(void*, void*, int) = nullptr;
    int (*SSL_write)(void*, const void*, int) = nullptr;
    int (*SSL_get_error)(const void*, int) = nullptr;
    int (*SSL_shutdown)(void*) = nullptr;
    long (*SSL_get_verify_result)(const void*) = nullptr;
    int (*SSL_pending)(const void*) = nullptr;
    const char* (*SSL_get_version)(const void*) = nullptr;
    unsigned long (*OpenSSL_version_num)() = nullptr;
    const char* (*X509_verify_cert_error_string)(long) = nullptr;
    int (*X509_VERIFY_PARAM_set1_ip_asc)(void*, const char*) = nullptr;
    unsigned long (*ERR_get_error)() = nullptr;
    unsigned long (*ERR_peek_error)() = nullptr;
    void (*ERR_clear_error)() = nullptr;
    void (*ERR_error_string_n)(unsigned long, char*, size_t) = nullptr;

    bool ok() const { return ctx != nullptr; }
};

template <class Fn>
bool sym(void* h, void* h2, const char* name, Fn& out) {
    void* p = h ? ::dlsym(h, name) : nullptr;
    if (!p && h2) p = ::dlsym(h2, name);
    out = reinterpret_cast<Fn>(p);
    return p != nullptr;
}

bool file_exists(const char* p) {
    struct stat st{};
    return ::stat(p, &st) == 0;
}

Lib* load() {
    auto* L = new Lib();
    static constexpr const char* kPairs[][2] = {
        {"libssl.so.3", "libcrypto.so.3"},
        {"libssl.so.1.1", "libcrypto.so.1.1"},
    };
    for (const auto& pair : kPairs) {
        void* s = ::dlopen(pair[0], RTLD_NOW | RTLD_LOCAL);
        if (!s) continue;
        void* c = ::dlopen(pair[1], RTLD_NOW | RTLD_LOCAL);
        L->ssl_handle = s;
        L->crypto_handle = c;
        break;
    }
    if (!L->ssl_handle) {
        L->error = "TLS unavailable: neither libssl.so.3 nor libssl.so.1.1 could be loaded (install OpenSSL)";
        return L;
    }
    void* S = L->ssl_handle;
    void* C = L->crypto_handle;
    bool ok = true;
    ok &= sym(S, C, "TLS_client_method", L->TLS_client_method);
    ok &= sym(S, C, "SSL_CTX_new", L->SSL_CTX_new);
    ok &= sym(S, C, "SSL_CTX_set_default_verify_paths", L->SSL_CTX_set_default_verify_paths);
    ok &= sym(S, C, "SSL_CTX_load_verify_locations", L->SSL_CTX_load_verify_locations);
    ok &= sym(S, C, "SSL_CTX_ctrl", L->SSL_CTX_ctrl);
    ok &= sym(S, C, "SSL_new", L->SSL_new);
    ok &= sym(S, C, "SSL_free", L->SSL_free);
    ok &= sym(S, C, "SSL_set_fd", L->SSL_set_fd);
    ok &= sym(S, C, "SSL_ctrl", L->SSL_ctrl);
    ok &= sym(S, C, "SSL_set1_host", L->SSL_set1_host);
    ok &= sym(S, C, "SSL_get0_param", L->SSL_get0_param);
    ok &= sym(S, C, "SSL_set_verify", L->SSL_set_verify);
    ok &= sym(S, C, "SSL_connect", L->SSL_connect);
    ok &= sym(S, C, "SSL_read", L->SSL_read);
    ok &= sym(S, C, "SSL_write", L->SSL_write);
    ok &= sym(S, C, "SSL_get_error", L->SSL_get_error);
    ok &= sym(S, C, "SSL_shutdown", L->SSL_shutdown);
    ok &= sym(S, C, "SSL_get_verify_result", L->SSL_get_verify_result);
    ok &= sym(S, C, "SSL_pending", L->SSL_pending);
    ok &= sym(S, C, "SSL_get_version", L->SSL_get_version);
    ok &= sym(C, S, "OpenSSL_version_num", L->OpenSSL_version_num);
    ok &= sym(C, S, "X509_verify_cert_error_string", L->X509_verify_cert_error_string);
    ok &= sym(C, S, "X509_VERIFY_PARAM_set1_ip_asc", L->X509_VERIFY_PARAM_set1_ip_asc);
    ok &= sym(C, S, "ERR_get_error", L->ERR_get_error);
    ok &= sym(C, S, "ERR_peek_error", L->ERR_peek_error);
    ok &= sym(C, S, "ERR_clear_error", L->ERR_clear_error);
    ok &= sym(C, S, "ERR_error_string_n", L->ERR_error_string_n);
    sym(S, C, "SSL_CTX_set_options", L->SSL_CTX_set_options);  // optional
    if (!ok) {
        L->error = "TLS unavailable: the system OpenSSL library is missing required functions (OpenSSL >= 1.1 needed)";
        return L;
    }
    L->version = L->OpenSSL_version_num();
    void* ctx = L->SSL_CTX_new(L->TLS_client_method());
    if (!ctx) {
        L->error = "TLS unavailable: SSL_CTX_new failed";
        return L;
    }
    L->SSL_CTX_ctrl(ctx, kSslCtrlSetMinProtoVersion, kTls12Version, nullptr);
    L->SSL_CTX_set_default_verify_paths(ctx);
    // Distribution trust stores, in case OpenSSL's compiled-in paths differ.
    static constexpr const char* kBundles[] = {
        "/etc/ssl/certs/ca-certificates.crt",                 // Debian/Ubuntu/Arch/Gentoo
        "/etc/pki/tls/certs/ca-bundle.crt",                   // Fedora/RHEL
        "/etc/ssl/ca-bundle.pem",                             // openSUSE
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // RHEL 7+
        "/etc/ssl/cert.pem",                                  // Alpine and others
    };
    for (const char* b : kBundles) {
        if (file_exists(b)) {
            L->SSL_CTX_load_verify_locations(ctx, b, nullptr);
            break;
        }
    }
    if (file_exists("/etc/ssl/certs")) L->SSL_CTX_load_verify_locations(ctx, nullptr, "/etc/ssl/certs");
    if (L->version >= 0x30000000UL && L->SSL_CTX_set_options) L->SSL_CTX_set_options(ctx, kSslOpIgnoreUnexpectedEof);
    L->ERR_clear_error();
    L->ctx = ctx;
    return L;
}

Lib& lib() {
    static Lib* l = load();  // intentionally never unloaded
    return *l;
}

std::string ssl_error_text(Lib& L) {
    unsigned long e = L.ERR_get_error();
    if (!e) return "unknown TLS error";
    char buf[256];
    L.ERR_error_string_n(e, buf, sizeof(buf));
    return buf;
}

// OpenSSL writes with write(2), which raises SIGPIPE on a closed connection.
// Block it in every thread that uses TLS (the write then fails with EPIPE).
void block_sigpipe_once() {
    thread_local bool done = false;
    if (done) return;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
    done = true;
}

}  // namespace

struct TlsStream::Impl {
    void* ssl = nullptr;
    bool established = false;
    bool verify = false;
    bool eof = false;
    std::string host;
    ~Impl() {
        if (ssl) lib().SSL_free(ssl);
    }
};

bool TlsStream::available(std::string* why) {
    Lib& L = lib();
    if (L.ok()) return true;
    if (why) *why = L.error;
    return false;
}

TlsStream::TlsStream(BlockingSocket sock) : sock_(std::move(sock)), impl_(std::make_unique<Impl>()) {}
TlsStream::~TlsStream() = default;

Error TlsStream::handshake(std::string_view host_in, bool verify, TimePoint dl) {
    auto& m = *impl_;
    Lib& L = lib();
    if (!L.ok()) return Error(Errc::unsupported, L.error);
    if (m.ssl) return Error(Errc::invalid_argument, "TLS handshake already performed");
    if (!sock_.is_open()) return Error(Errc::invalid_argument, "socket not open");
    block_sigpipe_once();
    std::string_view h = host_in;
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    m.host = std::string(h);
    m.verify = verify;
    const bool is_ip = IpAddress::parse(h).has_value();

    L.ERR_clear_error();
    m.ssl = L.SSL_new(L.ctx);
    if (!m.ssl) return Error(Errc::tls_error, "SSL_new failed: " + ssl_error_text(L));
    if (L.SSL_set_fd(m.ssl, static_cast<int>(sock_.native_handle())) != 1)
        return Error(Errc::tls_error, "SSL_set_fd failed: " + ssl_error_text(L));
    if (!is_ip) L.SSL_ctrl(m.ssl, kSslCtrlSetTlsextHostname, kTlsextNametypeHostName, const_cast<char*>(m.host.c_str()));
    if (verify) {
        L.SSL_set_verify(m.ssl, kSslVerifyPeer, nullptr);
        int r = is_ip ? L.X509_VERIFY_PARAM_set1_ip_asc(L.SSL_get0_param(m.ssl), m.host.c_str())
                      : L.SSL_set1_host(m.ssl, m.host.c_str());
        if (r != 1) return Error(Errc::tls_error, "cannot set the expected certificate name for " + m.host);
    } else {
        L.SSL_set_verify(m.ssl, kSslVerifyNone, nullptr);
    }
    for (;;) {
        L.ERR_clear_error();
        int r = L.SSL_connect(m.ssl);
        if (r == 1) break;
        int e = L.SSL_get_error(m.ssl, r);
        if (e == kSslErrorWantRead) {
            if (Error we = sock_.wait_readable(dl)) return we;
            continue;
        }
        if (e == kSslErrorWantWrite) {
            if (Error we = sock_.wait_writable(dl)) return we;
            continue;
        }
        if (sock_.interrupted()) return Error(Errc::aborted, "cancelled");
        if (verify) {
            long vr = L.SSL_get_verify_result(m.ssl);
            if (vr != kX509VOk)
                return Error(Errc::tls_error, static_cast<int>(vr),
                             std::string("certificate verification failed for ") + m.host + ": " +
                                 L.X509_verify_cert_error_string(vr));
        }
        if (e == kSslErrorSyscall && L.ERR_peek_error() == 0)
            return Error(Errc::tls_error, errno, "connection closed during the TLS handshake with " + m.host);
        return Error(Errc::tls_error, "TLS handshake with " + m.host + " failed: " + ssl_error_text(L));
    }
    if (verify) {
        long vr = L.SSL_get_verify_result(m.ssl);
        if (vr != kX509VOk)
            return Error(Errc::tls_error, static_cast<int>(vr),
                         std::string("certificate verification failed for ") + m.host + ": " +
                             L.X509_verify_cert_error_string(vr));
    }
    m.established = true;
    return {};
}

Error TlsStream::write_all(ByteSpan data, TimePoint dl) {
    auto& m = *impl_;
    if (!m.established) return Error(Errc::invalid_argument, "TLS handshake not completed");
    Lib& L = lib();
    size_t off = 0;
    while (off < data.size()) {
        int len = static_cast<int>(std::min<size_t>(data.size() - off, INT_MAX / 2));
        L.ERR_clear_error();
        int r = L.SSL_write(m.ssl, data.data() + off, len);
        if (r > 0) {
            off += static_cast<size_t>(r);
            continue;
        }
        int e = L.SSL_get_error(m.ssl, r);
        if (e == kSslErrorWantWrite) {
            if (Error we = sock_.wait_writable(dl)) return we;
            continue;
        }
        if (e == kSslErrorWantRead) {
            if (Error we = sock_.wait_readable(dl)) return we;
            continue;
        }
        if (sock_.interrupted()) return Error(Errc::aborted, "cancelled");
        if (e == kSslErrorSyscall && L.ERR_peek_error() == 0)
            return detail::socket_error(errno ? errno : EPIPE, "TLS send");
        return Error(Errc::tls_error, "TLS send failed: " + ssl_error_text(L));
    }
    return {};
}

Error TlsStream::read_some(MutByteSpan buf, size_t& n, TimePoint dl) {
    auto& m = *impl_;
    n = 0;
    if (!m.established) return Error(Errc::invalid_argument, "TLS handshake not completed");
    if (buf.empty()) return Error(Errc::invalid_argument, "empty buffer");
    if (m.eof) return Error(Errc::eof);
    Lib& L = lib();
    for (;;) {
        int len = static_cast<int>(std::min<size_t>(buf.size(), INT_MAX / 2));
        L.ERR_clear_error();
        errno = 0;
        int r = L.SSL_read(m.ssl, buf.data(), len);
        if (r > 0) {
            n = static_cast<size_t>(r);
            return {};
        }
        int e = L.SSL_get_error(m.ssl, r);
        switch (e) {
            case kSslErrorWantRead:
                if (Error we = sock_.wait_readable(dl)) return we;
                continue;
            case kSslErrorWantWrite:
                if (Error we = sock_.wait_writable(dl)) return we;
                continue;
            case kSslErrorZeroReturn:
                m.eof = true;
                return Error(Errc::eof);
            case kSslErrorSyscall:
                if (sock_.interrupted()) return Error(Errc::aborted, "cancelled");
                if (L.ERR_peek_error() == 0 && (r == 0 || errno == 0)) {
                    m.eof = true;  // TCP close without close_notify (OpenSSL 1.1)
                    return Error(Errc::eof);
                }
                return detail::socket_error(errno, "TLS receive");
            case kSslErrorNone:
            case kSslErrorSsl:
            default:
                if (sock_.interrupted()) return Error(Errc::aborted, "cancelled");
                return Error(Errc::tls_error, "TLS receive failed: " + ssl_error_text(L));
        }
    }
}

void TlsStream::close() {
    auto& m = *impl_;
    if (m.ssl && m.established && sock_.is_open() && !sock_.interrupted()) {
        Lib& L = lib();
        L.ERR_clear_error();
        L.SSL_shutdown(m.ssl);  // sends close_notify; we don't wait for the peer's
        L.ERR_clear_error();
    }
    m.established = false;
    sock_.close();
}

std::string TlsStream::protocol() const {
    if (!impl_->established || !impl_->ssl) return {};
    const char* v = lib().SSL_get_version(impl_->ssl);
    std::string s = v ? v : "TLS";
    if (s.rfind("TLSv", 0) == 0) s = "TLS " + s.substr(4);
    return s;
}

bool TlsStream::has_buffered_data() const {
    return impl_->ssl && impl_->established && lib().SSL_pending(impl_->ssl) > 0;
}

}  // namespace mn::net

#endif  // __linux__
