// TLS client over SChannel (SSPI). Certificate validation is done manually
// with CertGetCertificateChain + CertVerifyCertificateChainPolicy(SSL) so the
// error messages are specific ("certificate expired", "name mismatch", ...).
#ifdef _WIN32

#include "net/detail/platform.hpp"
// SSPI / SChannel headers need windows.h first.
#include <wincrypt.h>
#define SCHANNEL_USE_BLACKLISTS 1
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4201)
#endif
#include <subauth.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include <schannel.h>
#define SECURITY_WIN32
#include <security.h>
#include <sspi.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

#include "base/encoding.hpp"
#include "net/tls.hpp"

namespace mn::net {

namespace {

constexpr size_t kMaxIn = 256 * 1024;
constexpr DWORD kReqFlags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                            ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_USE_SUPPLIED_CREDS;

std::string hex32(unsigned long v) {
    char b[16];
    std::snprintf(b, sizeof(b), "0x%08lX", v);
    return b;
}

std::string sec_text(SECURITY_STATUS st) {
    switch (st) {
        case SEC_E_ALGORITHM_MISMATCH: return "no common TLS version or cipher suite with the server";
        case SEC_E_ILLEGAL_MESSAGE: return "server sent an invalid or fatal TLS message (handshake failure)";
        case SEC_E_UNTRUSTED_ROOT: return "certificate is not trusted";
        case SEC_E_CERT_EXPIRED: return "certificate has expired";
        case SEC_E_WRONG_PRINCIPAL: return "certificate name does not match the host";
        case SEC_E_INVALID_TOKEN: return "invalid TLS data received";
        case SEC_E_DECRYPT_FAILURE: return "TLS decryption failed";
        case SEC_E_MESSAGE_ALTERED: return "TLS message integrity check failed";
        case SEC_E_INTERNAL_ERROR: return "SChannel internal error";
        case SEC_E_NO_CREDENTIALS: return "no TLS credentials available";
        case SEC_E_UNSUPPORTED_FUNCTION: return "TLS feature not supported (protocol disabled on this system?)";
        case SEC_E_CERT_UNKNOWN: return "unknown certificate problem";
        case SEC_E_INCOMPLETE_CREDENTIALS: return "server requires a client certificate";
        default: return "TLS error";
    }
}

Error tls_err(SECURITY_STATUS st, std::string_view what) {
    return Error(Errc::tls_error, static_cast<int>(st),
                 std::string(what) + ": " + sec_text(st) + " (" + hex32(static_cast<unsigned long>(st)) + ")");
}

std::string cert_text(DWORD e) {
    switch (static_cast<HRESULT>(e)) {
        case CERT_E_EXPIRED: return "certificate has expired or is not yet valid";
        case CERT_E_UNTRUSTEDROOT: return "certificate chain ends in an untrusted root";
        case CERT_E_CN_NO_MATCH: return "certificate name does not match the host";
        case CERT_E_CHAINING: return "certificate chain is incomplete";
        case CERT_E_WRONG_USAGE: return "certificate is not valid for server authentication";
        case CERT_E_REVOKED: return "certificate has been revoked";
        case CRYPT_E_REVOKED: return "certificate has been revoked";
        case TRUST_E_CERT_SIGNATURE: return "certificate signature is invalid";
        case CERT_E_INVALID_NAME: return "certificate has an invalid name";
        case CERT_E_ROLE: return "certificate cannot be used as a CA";
        default: return "certificate verification failed (" + hex32(e) + ")";
    }
}

struct Creds {
    CredHandle h{};
    SECURITY_STATUS status = SEC_E_INTERNAL_ERROR;
};

// One process-wide credential handle: thread-safe, and lets SChannel resume
// sessions across connections.
Creds& creds() {
    static Creds* c = [] {
        auto* r = new Creds();
        TimeStamp exp{};
        TLS_PARAMETERS tp{};
        tp.grbitDisabledProtocols = SP_PROT_PCT1_CLIENT | SP_PROT_SSL2_CLIENT | SP_PROT_SSL3_CLIENT |
                                    SP_PROT_TLS1_0_CLIENT | SP_PROT_TLS1_1_CLIENT;
        SCH_CREDENTIALS sc{};
        sc.dwVersion = SCH_CREDENTIALS_VERSION;
        sc.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
        sc.cTlsParameters = 1;
        sc.pTlsParameters = &tp;
        r->status = ::AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
                                                nullptr, &sc, nullptr, nullptr, &r->h, &exp);
        if (r->status != SEC_E_OK) {
            // Older Windows: legacy structure, TLS 1.2 only.
            SCHANNEL_CRED old{};
            old.dwVersion = SCHANNEL_CRED_VERSION;
            old.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
            old.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
            r->status = ::AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
                                                    nullptr, &old, nullptr, nullptr, &r->h, &exp);
        }
        return r;
    }();
    return *c;
}

void free_buf(SecBuffer& b) {
    if (b.pvBuffer) {
        ::FreeContextBuffer(b.pvBuffer);
        b.pvBuffer = nullptr;
        b.cbBuffer = 0;
    }
}

}  // namespace

struct TlsStream::Impl {
    CtxtHandle ctx{};
    bool have_ctx = false;
    bool established = false;
    bool eof = false;
    SecPkgContext_StreamSizes sizes{};
    std::vector<u8> in;  // ciphertext received, not yet consumed
    size_t in_len = 0;
    std::vector<u8> plain;  // decrypted, not yet returned
    size_t plain_off = 0, plain_len = 0;
    std::vector<u8> out;
    std::wstring target;  // SNI / name for SChannel (empty for IP literals)
    std::wstring verify_name;
    std::string host;

    ~Impl() {
        if (have_ctx) ::DeleteSecurityContext(&ctx);
    }

    Error recv_more(BlockingSocket& s, TimePoint dl) {
        if (in.size() - in_len < 16 * 1024) {
            if (in.size() >= kMaxIn) return Error(Errc::tls_error, "TLS record too large");
            in.resize(std::min(kMaxIn, std::max<size_t>(in.size() * 2, 32 * 1024)));
        }
        size_t n = 0;
        if (Error e = s.read_some(MutByteSpan(in.data() + in_len, in.size() - in_len), n, dl)) return e;
        in_len += n;
        return {};
    }

    SEC_WCHAR* target_ptr() { return target.empty() ? nullptr : target.data(); }

    // Drives InitializeSecurityContext with the bytes in `in` until SEC_E_OK.
    Error handshake_loop(BlockingSocket& s, TimePoint dl) {
        for (int guard = 0; guard < 1000; ++guard) {
            if (in_len == 0) {
                if (Error e = recv_more(s, dl)) {
                    if (e.code == Errc::eof) return Error(Errc::tls_error, "server closed the connection during the TLS handshake");
                    return e;
                }
            }
            SecBuffer inb[2];
            inb[0] = {static_cast<ULONG>(in_len), SECBUFFER_TOKEN, in.data()};
            inb[1] = {0, SECBUFFER_EMPTY, nullptr};
            SecBufferDesc ind{SECBUFFER_VERSION, 2, inb};
            SecBuffer outb[2];
            outb[0] = {0, SECBUFFER_TOKEN, nullptr};
            outb[1] = {0, SECBUFFER_ALERT, nullptr};
            SecBufferDesc outd{SECBUFFER_VERSION, 2, outb};
            ULONG attrs = 0;
            TimeStamp ts{};
            SECURITY_STATUS st = ::InitializeSecurityContextW(&creds().h, &ctx, target_ptr(), kReqFlags, 0, 0, &ind, 0,
                                                              nullptr, &outd, &attrs, &ts);
            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                free_buf(outb[0]);
                free_buf(outb[1]);
                if (Error e = recv_more(s, dl)) {
                    if (e.code == Errc::eof) return Error(Errc::tls_error, "server closed the connection during the TLS handshake");
                    return e;
                }
                continue;
            }
            Error send_err;
            if (outb[0].cbBuffer && outb[0].pvBuffer)
                send_err = s.write_all(ByteSpan(static_cast<const u8*>(outb[0].pvBuffer), outb[0].cbBuffer), dl);
            free_buf(outb[0]);
            free_buf(outb[1]);
            if (st == SEC_I_INCOMPLETE_CREDENTIALS) continue;  // no client certificate: retry with the same input
            if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
                if (send_err) return send_err;
                if (inb[1].BufferType == SECBUFFER_EXTRA && inb[1].cbBuffer > 0) {
                    std::memmove(in.data(), in.data() + (in_len - inb[1].cbBuffer), inb[1].cbBuffer);
                    in_len = inb[1].cbBuffer;
                } else {
                    in_len = 0;
                }
                if (st == SEC_E_OK) return {};
                continue;
            }
            return tls_err(st, "TLS handshake with " + host);
        }
        return Error(Errc::tls_error, "TLS handshake did not converge");
    }

    Error verify_certificate() {
        PCCERT_CONTEXT cert = nullptr;
        SECURITY_STATUS st = ::QueryContextAttributesW(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &cert);
        if (st != SEC_E_OK || !cert) return Error(Errc::tls_error, "server did not send a certificate");
        LPSTR usages[] = {const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH), const_cast<LPSTR>(szOID_SERVER_GATED_CRYPTO),
                          const_cast<LPSTR>(szOID_SGC_NETSCAPE)};
        CERT_CHAIN_PARA cp{};
        cp.cbSize = sizeof(cp);
        cp.RequestedUsage.dwType = USAGE_MATCH_TYPE_OR;
        cp.RequestedUsage.Usage.cUsageIdentifier = 3;
        cp.RequestedUsage.Usage.rgpszUsageIdentifier = usages;
        PCCERT_CHAIN_CONTEXT chain = nullptr;
        if (!::CertGetCertificateChain(nullptr, cert, nullptr, cert->hCertStore, &cp, 0, nullptr, &chain)) {
            DWORD e = ::GetLastError();
            ::CertFreeCertificateContext(cert);
            return Error(Errc::tls_error, static_cast<int>(e), "could not build the certificate chain for " + host);
        }
        HTTPSPolicyCallbackData https{};
        https.cbStruct = sizeof(https);
        https.dwAuthType = AUTHTYPE_SERVER;
        https.fdwChecks = 0;
        https.pwszServerName = verify_name.data();
        CERT_CHAIN_POLICY_PARA pp{};
        pp.cbSize = sizeof(pp);
        pp.pvExtraPolicyPara = &https;
        CERT_CHAIN_POLICY_STATUS ps{};
        ps.cbSize = sizeof(ps);
        BOOL ok = ::CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &pp, &ps);
        DWORD gle = ok ? 0 : ::GetLastError();
        ::CertFreeCertificateChain(chain);
        ::CertFreeCertificateContext(cert);
        if (!ok) return Error(Errc::tls_error, static_cast<int>(gle), "certificate policy check failed for " + host);
        if (ps.dwError != 0) return Error(Errc::tls_error, static_cast<int>(ps.dwError), cert_text(ps.dwError) + " (" + host + ")");
        return {};
    }
};

bool TlsStream::available(std::string* why) {
    if (creds().status == SEC_E_OK) return true;
    if (why) *why = "SChannel credentials unavailable: " + sec_text(creds().status);
    return false;
}

TlsStream::TlsStream(BlockingSocket sock) : sock_(std::move(sock)), impl_(std::make_unique<Impl>()) {}
TlsStream::~TlsStream() = default;

Error TlsStream::handshake(std::string_view host, bool verify, TimePoint dl) {
    auto& m = *impl_;
    if (m.have_ctx) return Error(Errc::invalid_argument, "TLS handshake already performed");
    std::string why;
    if (!available(&why)) return Error(Errc::unsupported, why);
    m.host = std::string(host);
    std::string_view h = host;
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    bool is_ip = IpAddress::parse(h).has_value();
    m.verify_name = utf8_to_wide(h);
    m.target = is_ip ? std::wstring() : m.verify_name;

    SecBuffer outb{0, SECBUFFER_TOKEN, nullptr};
    SecBufferDesc outd{SECBUFFER_VERSION, 1, &outb};
    ULONG attrs = 0;
    TimeStamp ts{};
    SECURITY_STATUS st = ::InitializeSecurityContextW(&creds().h, nullptr, m.target_ptr(), kReqFlags, 0, 0, nullptr, 0,
                                                      &m.ctx, &outd, &attrs, &ts);
    if (st != SEC_I_CONTINUE_NEEDED) {
        free_buf(outb);
        return tls_err(st, "starting TLS handshake with " + m.host);
    }
    m.have_ctx = true;
    Error e;
    if (outb.cbBuffer && outb.pvBuffer) e = sock_.write_all(ByteSpan(static_cast<const u8*>(outb.pvBuffer), outb.cbBuffer), dl);
    free_buf(outb);
    if (e) return e;
    if (Error he = m.handshake_loop(sock_, dl)) return he;
    st = ::QueryContextAttributesW(&m.ctx, SECPKG_ATTR_STREAM_SIZES, &m.sizes);
    if (st != SEC_E_OK) return tls_err(st, "querying TLS stream sizes");
    if (verify)
        if (Error ve = m.verify_certificate()) return ve;
    m.established = true;
    return {};
}

Error TlsStream::write_all(ByteSpan data, TimePoint dl) {
    auto& m = *impl_;
    if (!m.established) return Error(Errc::invalid_argument, "TLS handshake not completed");
    size_t off = 0;
    while (off < data.size()) {
        size_t chunk = std::min<size_t>(data.size() - off, m.sizes.cbMaximumMessage);
        m.out.resize(m.sizes.cbHeader + chunk + m.sizes.cbTrailer);
        std::memcpy(m.out.data() + m.sizes.cbHeader, data.data() + off, chunk);
        SecBuffer b[4];
        b[0] = {m.sizes.cbHeader, SECBUFFER_STREAM_HEADER, m.out.data()};
        b[1] = {static_cast<ULONG>(chunk), SECBUFFER_DATA, m.out.data() + m.sizes.cbHeader};
        b[2] = {m.sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, m.out.data() + m.sizes.cbHeader + chunk};
        b[3] = {0, SECBUFFER_EMPTY, nullptr};
        SecBufferDesc d{SECBUFFER_VERSION, 4, b};
        SECURITY_STATUS st = ::EncryptMessage(&m.ctx, 0, &d, 0);
        if (st != SEC_E_OK) return tls_err(st, "encrypting");
        size_t total = static_cast<size_t>(b[0].cbBuffer) + b[1].cbBuffer + b[2].cbBuffer;
        if (Error e = sock_.write_all(ByteSpan(m.out.data(), total), dl)) return e;
        off += chunk;
    }
    return {};
}

Error TlsStream::read_some(MutByteSpan buf, size_t& n, TimePoint dl) {
    auto& m = *impl_;
    n = 0;
    if (!m.established) return Error(Errc::invalid_argument, "TLS handshake not completed");
    if (buf.empty()) return Error(Errc::invalid_argument, "empty buffer");
    if (m.plain_len > 0) {
        n = std::min(buf.size(), m.plain_len);
        std::memcpy(buf.data(), m.plain.data() + m.plain_off, n);
        m.plain_off += n;
        m.plain_len -= n;
        return {};
    }
    if (m.eof) return Error(Errc::eof);
    for (;;) {
        if (m.in_len > 0) {
            SecBuffer b[4];
            b[0] = {static_cast<ULONG>(m.in_len), SECBUFFER_DATA, m.in.data()};
            b[1] = {0, SECBUFFER_EMPTY, nullptr};
            b[2] = {0, SECBUFFER_EMPTY, nullptr};
            b[3] = {0, SECBUFFER_EMPTY, nullptr};
            SecBufferDesc d{SECBUFFER_VERSION, 4, b};
            SECURITY_STATUS st = ::DecryptMessage(&m.ctx, &d, 0, nullptr);
            if (st == SEC_E_OK || st == SEC_I_RENEGOTIATE || st == SEC_I_CONTEXT_EXPIRED) {
                SecBuffer* data = nullptr;
                SecBuffer* extra = nullptr;
                for (int i = 1; i < 4; ++i) {
                    if (b[i].BufferType == SECBUFFER_DATA) data = &b[i];
                    if (b[i].BufferType == SECBUFFER_EXTRA) extra = &b[i];
                }
                size_t got = 0;
                if (data && data->cbBuffer > 0) {
                    const u8* p = static_cast<const u8*>(data->pvBuffer);
                    got = std::min<size_t>(buf.size(), data->cbBuffer);
                    std::memcpy(buf.data(), p, got);
                    if (data->cbBuffer > got) {
                        m.plain.assign(p + got, p + data->cbBuffer);
                        m.plain_off = 0;
                        m.plain_len = m.plain.size();
                    }
                }
                if (extra && extra->cbBuffer > 0) {
                    std::memmove(m.in.data(), extra->pvBuffer, extra->cbBuffer);
                    m.in_len = extra->cbBuffer;
                } else {
                    m.in_len = 0;
                }
                if (st == SEC_I_CONTEXT_EXPIRED) m.eof = true;  // close_notify
                if (st == SEC_I_RENEGOTIATE) {
                    // TLS 1.3 post-handshake messages (session tickets, key
                    // updates) arrive this way; feed them to the context.
                    if (m.in_len == 0) return Error(Errc::tls_error, "server requested TLS renegotiation (unsupported)");
                    if (Error e = m.handshake_loop(sock_, dl)) return e;
                    ::QueryContextAttributesW(&m.ctx, SECPKG_ATTR_STREAM_SIZES, &m.sizes);
                }
                if (got > 0) {
                    n = got;
                    return {};
                }
                if (m.eof) return Error(Errc::eof);
                continue;
            }
            if (st != SEC_E_INCOMPLETE_MESSAGE) return tls_err(st, "decrypting data from " + m.host);
        }
        if (Error e = m.recv_more(sock_, dl)) {
            if (e.code == Errc::eof) m.eof = true;
            return e;
        }
    }
}

void TlsStream::close() {
    auto& m = *impl_;
    if (m.established && m.have_ctx && sock_.is_open() && !sock_.interrupted()) {
        DWORD type = SCHANNEL_SHUTDOWN;
        SecBuffer b{sizeof(type), SECBUFFER_TOKEN, &type};
        SecBufferDesc d{SECBUFFER_VERSION, 1, &b};
        if (::ApplyControlToken(&m.ctx, &d) == SEC_E_OK) {
            SecBuffer ob{0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc od{SECBUFFER_VERSION, 1, &ob};
            ULONG attrs = 0;
            TimeStamp ts{};
            SECURITY_STATUS st = ::InitializeSecurityContextW(&creds().h, &m.ctx, m.target_ptr(), kReqFlags, 0, 0,
                                                              nullptr, 0, nullptr, &od, &attrs, &ts);
            if ((st == SEC_E_OK || st == SEC_I_CONTEXT_EXPIRED) && ob.pvBuffer && ob.cbBuffer)
                (void)sock_.write_all(ByteSpan(static_cast<const u8*>(ob.pvBuffer), ob.cbBuffer),
                                      Clock::now() + std::chrono::milliseconds(500));
            free_buf(ob);
        }
    }
    m.established = false;
    sock_.close();
}

std::string TlsStream::protocol() const {
    if (!impl_->established) return {};
    SecPkgContext_ConnectionInfo ci{};
    if (::QueryContextAttributesW(const_cast<CtxtHandle*>(&impl_->ctx), SECPKG_ATTR_CONNECTION_INFO, &ci) != SEC_E_OK)
        return "TLS";
    if (ci.dwProtocol & SP_PROT_TLS1_3_CLIENT) return "TLS 1.3";
    if (ci.dwProtocol & SP_PROT_TLS1_2_CLIENT) return "TLS 1.2";
    return "TLS";
}

bool TlsStream::has_buffered_data() const { return impl_->plain_len > 0 || impl_->in_len > 0; }

}  // namespace mn::net

#endif  // _WIN32
