// Minimal SMTPS client: WinSock TCP + SChannel TLS 1.2 + SMTP AUTH LOGIN.
// Windows system DLLs only (ws2_32, secur32, crypt32); no external TLS library.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <security.h>
#include <schannel.h>
#include <wincrypt.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace capture_notify::smtp {

// Scoped Winsock reference (WSAStartup/WSACleanup are reference-counted per process).
class WsaScope final {
public:
    WsaScope() noexcept {
        WSADATA data{};
        started_ = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
    }
    ~WsaScope() {
        if (started_) WSACleanup();
    }
    WsaScope(const WsaScope&) = delete;
    WsaScope& operator=(const WsaScope&) = delete;
    explicit operator bool() const noexcept { return started_; }

private:
    bool started_{false};
};

// Cooperative cancellation for blocking SMTP socket operations during plugin Stop/Unload.
struct CancelToken final {
    std::atomic_bool cancelled{false};
    std::mutex lock;
    SOCKET activeSocket{INVALID_SOCKET};

    void Reset() noexcept {
        std::scoped_lock guard(lock);
        cancelled.store(false, std::memory_order_release);
        activeSocket = INVALID_SOCKET;
    }

    bool IsCancelled() const noexcept { return cancelled.load(std::memory_order_acquire); }

    bool RegisterSocket(SOCKET s) noexcept {
        std::scoped_lock guard(lock);
        if (cancelled.load(std::memory_order_acquire)) return false;
        activeSocket = s;
        return true;
    }

    void UnregisterSocket(SOCKET s) noexcept {
        std::scoped_lock guard(lock);
        if (activeSocket == s) activeSocket = INVALID_SOCKET;
    }

    void Cancel() noexcept {
        std::scoped_lock guard(lock);
        cancelled.store(true, std::memory_order_release);
        if (activeSocket != INVALID_SOCKET) {
            shutdown(activeSocket, SD_BOTH);
        }
    }
};

inline bool IsValidSmtpHost(std::string_view host) noexcept {
    if (host.empty() || host.size() > 255) return false;
    for (unsigned char ch : host) {
        if (ch <= 0x20 || ch >= 0x7F) return false;
    }
    return true;
}

// Reject CR/LF, angle brackets, control chars, and whitespace to prevent SMTP command/header injection.
inline bool IsValidSmtpAddress(std::string_view addr) noexcept {
    if (addr.empty() || addr.size() > 254) return false;
    std::size_t atCount = 0;
    std::size_t atPos = std::string_view::npos;
    for (std::size_t i = 0; i < addr.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(addr[i]);
        if (ch <= 0x20 || ch >= 0x7F || ch == '<' || ch == '>' || ch == '\r' || ch == '\n') return false;
        if (ch == '@') {
            ++atCount;
            atPos = i;
        }
    }
    return atCount == 1 && atPos > 0 && atPos + 1 < addr.size();
}

inline std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}

inline std::string Base64(const unsigned char* data, std::size_t size) {
    static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((size + 2) / 3) * 4);
    std::size_t i = 0;
    while (i + 3 <= size) {
        const unsigned v = (static_cast<unsigned>(data[i]) << 16) | (static_cast<unsigned>(data[i + 1]) << 8) |
                           static_cast<unsigned>(data[i + 2]);
        out += kTable[(v >> 18) & 63];
        out += kTable[(v >> 12) & 63];
        out += kTable[(v >> 6) & 63];
        out += kTable[v & 63];
        i += 3;
    }
    if (i < size) {
        unsigned v = static_cast<unsigned>(data[i]) << 16;
        if (i + 1 < size) v |= static_cast<unsigned>(data[i + 1]) << 8;
        out += kTable[(v >> 18) & 63];
        out += kTable[(v >> 12) & 63];
        out += (i + 1 < size) ? kTable[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

inline std::string Base64(std::string_view text) {
    return Base64(reinterpret_cast<const unsigned char*>(text.data()), text.size());
}

inline std::string HexStatus(unsigned long status) {
    char buf[24]{};
    std::snprintf(buf, sizeof buf, "0x%08lX", status);
    return buf;
}

// One blocking TLS connection with full Schannel + CryptoAPI certificate & hostname validation.
// Every operation is bounded by timeouts and cooperative cancellation, running on the sender thread only.
class TlsSocket final {
public:
    explicit TlsSocket(CancelToken* cancel = nullptr) : cancel_(cancel) {}
    ~TlsSocket() { Close(); }
    TlsSocket(const TlsSocket&) = delete;
    TlsSocket& operator=(const TlsSocket&) = delete;

    bool Connect(const std::string& host, std::uint16_t port, std::string& error) {
        if (!wsa_) {
            error = "WSAStartup failed";
            return false;
        }
        if (IsCancelled()) {
            error = "SMTP operation cancelled";
            return false;
        }
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* result = nullptr;
        const std::string portText = std::to_string(port);
        // Synchronous DNS resolution is intentionally used here for stack/lifetime simplicity across
        // MSVC and MinGW toolchains; it is bounded by the OS resolver timeout and cannot be aborted
        // mid-lookup by CancelToken, whereas connect(), TLS handshake, and SMTP I/O below all honour
        // cooperative cancellation.
        if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &result) != 0 || !result) {
            error = "DNS lookup failed for " + host;
            return false;
        }
        SOCKET connected = INVALID_SOCKET;
        for (auto* it = result; it; it = it->ai_next) {
            if (IsCancelled()) break;
            SOCKET s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            u_long nonblock = 1;
            ioctlsocket(s, FIONBIO, &nonblock);
            const int rc = connect(s, it->ai_addr, static_cast<int>(it->ai_addrlen));
            bool ok = rc == 0;
            if (!ok && WSAGetLastError() == WSAEWOULDBLOCK) {
                // Poll in 200 ms slices so StopWorker() can abort promptly during connect().
                for (int slice = 0; slice < 50; ++slice) {
                    if (IsCancelled()) break;
                    fd_set writable;
                    fd_set failed;
                    FD_ZERO(&writable);
                    FD_ZERO(&failed);
                    FD_SET(s, &writable);
                    FD_SET(s, &failed);
                    timeval tv{0, 200000};
                    const int sel = select(0, nullptr, &writable, &failed, &tv);
                    if (sel > 0) {
                        int soError = 0;
                        int length = sizeof(soError);
                        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soError), &length) == 0 &&
                            soError == 0 && FD_ISSET(s, &writable)) {
                            ok = true;
                        }
                        break;
                    }
                    if (sel < 0) break;
                }
            }
            if (!ok) {
                closesocket(s);
                continue;
            }
            nonblock = 0;
            ioctlsocket(s, FIONBIO, &nonblock);
            DWORD timeout = 15000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);
            if (cancel_ && !cancel_->RegisterSocket(s)) {
                closesocket(s);
                break;
            }
            connected = s;
            break;
        }
        freeaddrinfo(result);
        if (connected == INVALID_SOCKET) {
            error = IsCancelled() ? "SMTP operation cancelled"
                                  : ("TCP connect to " + host + ":" + portText + " failed");
            return false;
        }
        sock_ = connected;
        host_ = host;
        return Handshake(error);
    }

    bool Write(std::string_view data, std::string& error) {
        if (!contextReady_) {
            error = "TLS is not connected";
            return false;
        }
        if (IsCancelled()) {
            error = "SMTP operation cancelled";
            return false;
        }
        std::size_t offset = 0;
        while (offset < data.size()) {
            const std::size_t chunk = std::min<std::size_t>(data.size() - offset, sizes_.cbMaximumMessage);
            std::vector<unsigned char> packet(sizes_.cbHeader + chunk + sizes_.cbTrailer);
            SecBuffer buffers[3]{};
            buffers[0].BufferType = SECBUFFER_STREAM_HEADER;
            buffers[0].pvBuffer = packet.data();
            buffers[0].cbBuffer = sizes_.cbHeader;
            buffers[1].BufferType = SECBUFFER_DATA;
            buffers[1].pvBuffer = packet.data() + sizes_.cbHeader;
            std::memcpy(buffers[1].pvBuffer, data.data() + offset, chunk);
            buffers[1].cbBuffer = static_cast<unsigned long>(chunk);
            buffers[2].BufferType = SECBUFFER_STREAM_TRAILER;
            buffers[2].pvBuffer = packet.data() + sizes_.cbHeader + chunk;
            buffers[2].cbBuffer = sizes_.cbTrailer;
            SecBufferDesc desc{SECBUFFER_VERSION, 3, buffers};
            if (EncryptMessage(&context_, 0, &desc, 0) != SEC_E_OK) {
                error = "TLS encrypt failed";
                return false;
            }
            for (const auto& buffer : buffers) {
                if (buffer.cbBuffer > 0 && buffer.pvBuffer) {
                    if (!SendRaw(buffer.pvBuffer, buffer.cbBuffer)) {
                        error = IsCancelled() ? "SMTP operation cancelled" : "TLS send failed";
                        return false;
                    }
                }
            }
            offset += chunk;
        }
        return true;
    }

    bool ReadLine(std::string& line, std::string& error) {
        static constexpr std::size_t kMaxPlainBuffer = 65536;
        for (;;) {
            const auto newline = plain_.find('\n');
            if (newline != std::string::npos) {
                line = plain_.substr(0, newline);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                plain_.erase(0, newline + 1);
                if (line.size() > 8192) line.resize(8192);
                return true;
            }
            if (plain_.size() > kMaxPlainBuffer) {
                error = "SMTP reply line exceeded buffer limit";
                return false;
            }
            if (!FillPlain(error)) return false;
        }
    }

    void Close() noexcept {
        if (contextReady_) {
            DeleteSecurityContext(&context_);
            contextReady_ = false;
        }
        if (credentialReady_) {
            FreeCredentialsHandle(&credential_);
            credentialReady_ = false;
        }
        if (sock_ != INVALID_SOCKET) {
            if (cancel_) cancel_->UnregisterSocket(sock_);
            shutdown(sock_, SD_SEND);
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
        plain_.clear();
        encrypted_.clear();
    }

private:
    bool IsCancelled() const noexcept { return cancel_ && cancel_->IsCancelled(); }

    bool SendRaw(const void* data, std::size_t size) {
        const char* cursor = static_cast<const char*>(data);
        while (size > 0) {
            if (IsCancelled()) return false;
            const int chunk = static_cast<int>(std::min<std::size_t>(size, 1u << 20));
            const int sent = send(sock_, cursor, chunk, 0);
            if (sent <= 0) return false;
            cursor += sent;
            size -= static_cast<std::size_t>(sent);
        }
        return true;
    }

    bool RecvSome(std::vector<unsigned char>& out) {
        if (IsCancelled()) return false;
        static constexpr std::size_t kMaxEncryptedBuffer = 262144;
        if (out.size() >= kMaxEncryptedBuffer) return false;
        unsigned char buffer[16384];
        const int got = recv(sock_, reinterpret_cast<char*>(buffer), sizeof buffer, 0);
        if (got <= 0) return false;
        out.insert(out.end(), buffer, buffer + got);
        return true;
    }

    bool VerifyPeerCertificate(std::string& error) {
        PCCERT_CONTEXT cert = nullptr;
        const SECURITY_STATUS qst =
            QueryContextAttributesA(&context_, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &cert);
        if (qst != SEC_E_OK || !cert) {
            error = "TLS server certificate missing (" + HexStatus(static_cast<unsigned long>(qst)) + ")";
            return false;
        }
        struct CertGuard {
            PCCERT_CONTEXT ctx;
            ~CertGuard() {
                if (ctx) CertFreeCertificateContext(ctx);
            }
        } certGuard{cert};

        const std::wstring wideHost = Utf8ToWide(host_);
        if (wideHost.empty()) {
            error = "TLS target hostname is invalid";
            return false;
        }

        CERT_CHAIN_PARA chainPara{};
        chainPara.cbSize = sizeof(chainPara);
        PCCERT_CHAIN_CONTEXT chain = nullptr;
        if (!CertGetCertificateChain(nullptr, cert, nullptr, cert->hCertStore, &chainPara, 0, nullptr, &chain) ||
            !chain) {
            error = "TLS certificate chain build failed (" + HexStatus(GetLastError()) + ")";
            return false;
        }
        struct ChainGuard {
            PCCERT_CHAIN_CONTEXT ctx;
            ~ChainGuard() {
                if (ctx) CertFreeCertificateChain(ctx);
            }
        } chainGuard{chain};

        SSL_EXTRA_CERT_CHAIN_POLICY_PARA sslPolicy{};
        sslPolicy.cbSize = sizeof(sslPolicy);
        sslPolicy.dwAuthType = AUTHTYPE_SERVER;
        sslPolicy.fdwChecks = 0;
        sslPolicy.pwszServerName = const_cast<LPWSTR>(wideHost.c_str());

        CERT_CHAIN_POLICY_PARA policyPara{};
        policyPara.cbSize = sizeof(policyPara);
        policyPara.pvExtraPolicyPara = &sslPolicy;

        CERT_CHAIN_POLICY_STATUS policyStatus{};
        policyStatus.cbSize = sizeof(policyStatus);

        if (!CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &policyPara, &policyStatus)) {
            error = "TLS certificate policy verification failed (" + HexStatus(GetLastError()) + ")";
            return false;
        }
        if (policyStatus.dwError != 0) {
            error = "TLS server certificate rejected (" + HexStatus(policyStatus.dwError) + ")";
            return false;
        }
        return true;
    }

    bool Handshake(std::string& error) {
        SCHANNEL_CRED cred{};
        cred.dwVersion = SCHANNEL_CRED_VERSION;
        cred.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
        cred.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_AUTO_CRED_VALIDATION;
        TimeStamp expiry{};
        SECURITY_STATUS st = AcquireCredentialsHandleA(nullptr, const_cast<char*>(UNISP_NAME_A),
            SECPKG_CRED_OUTBOUND, nullptr, &cred, nullptr, nullptr, &credential_, &expiry);
        if (st != SEC_E_OK) {
            error = "TLS credential init failed (" + HexStatus(static_cast<unsigned long>(st)) + ")";
            return false;
        }
        credentialReady_ = true;

        constexpr DWORD kRequested = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                                     ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        std::vector<unsigned char> input;
        bool first = true;
        for (int round = 0; round < 32; ++round) {
            if (IsCancelled()) {
                error = "SMTP operation cancelled";
                return false;
            }
            SecBuffer inBuffers[2]{};
            SecBufferDesc inDesc{SECBUFFER_VERSION, 2, inBuffers};
            PSecBufferDesc pInput = nullptr;
            if (!input.empty()) {
                inBuffers[0].BufferType = SECBUFFER_TOKEN;
                inBuffers[0].pvBuffer = input.data();
                inBuffers[0].cbBuffer = static_cast<unsigned long>(input.size());
                inBuffers[1].BufferType = SECBUFFER_EMPTY;
                pInput = &inDesc;
            }
            SecBuffer outBuffer{};
            outBuffer.BufferType = SECBUFFER_TOKEN;
            SecBufferDesc outDesc{SECBUFFER_VERSION, 1, &outBuffer};
            DWORD attributes = 0;
            TimeStamp tokenExpiry{};
            st = InitializeSecurityContextA(&credential_, first ? nullptr : &context_,
                const_cast<char*>(host_.c_str()), kRequested, 0, SECURITY_NATIVE_DREP, pInput,
                0, first ? &context_ : nullptr, &outDesc, &attributes, &tokenExpiry);
            if (outBuffer.cbBuffer > 0 && outBuffer.pvBuffer) {
                const bool sent = SendRaw(outBuffer.pvBuffer, outBuffer.cbBuffer);
                FreeContextBuffer(outBuffer.pvBuffer);
                if (!sent) {
                    error = IsCancelled() ? "SMTP operation cancelled" : "TLS handshake send failed";
                    return false;
                }
            }
            if (st == SEC_E_OK) {
                contextReady_ = true;
                if (pInput && inBuffers[1].BufferType == SECBUFFER_EXTRA && inBuffers[1].cbBuffer > 0 &&
                    inBuffers[1].cbBuffer <= input.size()) {
                    std::vector<unsigned char> extra(inBuffers[1].cbBuffer);
                    std::memcpy(extra.data(), input.data() + input.size() - inBuffers[1].cbBuffer,
                        inBuffers[1].cbBuffer);
                    input.swap(extra);
                } else {
                    input.clear();
                }
                break;
            }
            if (st == SEC_I_CONTINUE_NEEDED) {
                if (pInput && inBuffers[1].BufferType == SECBUFFER_EXTRA && inBuffers[1].cbBuffer > 0 &&
                    inBuffers[1].cbBuffer <= input.size()) {
                    std::vector<unsigned char> extra(inBuffers[1].cbBuffer);
                    std::memcpy(extra.data(), input.data() + input.size() - inBuffers[1].cbBuffer,
                        inBuffers[1].cbBuffer);
                    input.swap(extra);
                } else {
                    input.clear();
                }
                if (!RecvSome(input)) {
                    error = IsCancelled() ? "SMTP operation cancelled" : "TLS handshake receive failed";
                    return false;
                }
                first = false;
                continue;
            }
            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                if (!RecvSome(input)) {
                    error = IsCancelled() ? "SMTP operation cancelled" : "TLS handshake receive failed";
                    return false;
                }
                first = false;
                continue;
            }
            error = "TLS handshake failed (" + HexStatus(static_cast<unsigned long>(st)) + ")";
            return false;
        }
        if (!contextReady_) {
            error = "TLS handshake did not complete";
            return false;
        }
        if (!VerifyPeerCertificate(error)) {
            return false;
        }
        SecPkgContext_StreamSizes sizes{};
        if (QueryContextAttributesA(&context_, SECPKG_ATTR_STREAM_SIZES, &sizes) != SEC_E_OK) {
            error = "TLS stream sizes are unavailable";
            return false;
        }
        sizes_ = sizes;
        encrypted_ = std::move(input);
        return true;
    }

    bool FillPlain(std::string& error) {
        static constexpr std::size_t kMaxPlainBuffer = 65536;
        for (int guard = 0; guard < 64; ++guard) {
            if (IsCancelled()) {
                error = "SMTP operation cancelled";
                return false;
            }
            if (!encrypted_.empty()) {
                SecBuffer buffers[4]{};
                buffers[0].BufferType = SECBUFFER_DATA;
                buffers[0].pvBuffer = encrypted_.data();
                buffers[0].cbBuffer = static_cast<unsigned long>(encrypted_.size());
                buffers[1].BufferType = SECBUFFER_EMPTY;
                buffers[2].BufferType = SECBUFFER_EMPTY;
                buffers[3].BufferType = SECBUFFER_EMPTY;
                SecBufferDesc desc{SECBUFFER_VERSION, 4, buffers};
                const SECURITY_STATUS st = DecryptMessage(&context_, &desc, 0, nullptr);
                if (st == SEC_E_INCOMPLETE_MESSAGE) {
                    // Read more raw bytes for this TLS record.
                } else if (st == SEC_E_OK || st == SEC_I_CONTEXT_EXPIRED || st == SEC_I_RENEGOTIATE) {
                    std::vector<unsigned char> extra;
                    for (const auto& buffer : buffers) {
                        if (buffer.BufferType == SECBUFFER_DATA && buffer.cbBuffer > 0 && buffer.pvBuffer) {
                            if (plain_.size() + buffer.cbBuffer > kMaxPlainBuffer + 8192) {
                                error = "SMTP response exceeded buffer limit";
                                return false;
                            }
                            plain_.append(static_cast<const char*>(buffer.pvBuffer), buffer.cbBuffer);
                        } else if (buffer.BufferType == SECBUFFER_EXTRA && buffer.cbBuffer > 0 &&
                                   buffer.cbBuffer <= encrypted_.size()) {
                            extra.assign(encrypted_.end() - buffer.cbBuffer, encrypted_.end());
                        }
                    }
                    encrypted_.swap(extra);
                    if (st == SEC_I_CONTEXT_EXPIRED) {
                        error = "TLS connection closed by the server";
                        return false;
                    }
                    if (st == SEC_I_RENEGOTIATE) {
                        error = "TLS renegotiation is not supported";
                        return false;
                    }
                    if (!plain_.empty()) return true;
                    if (!encrypted_.empty()) continue;
                } else {
                    error = "TLS decrypt failed (" + HexStatus(static_cast<unsigned long>(st)) + ")";
                    return false;
                }
            }
            if (!RecvSome(encrypted_)) {
                error = IsCancelled() ? "SMTP operation cancelled" : "TLS receive failed";
                return false;
            }
        }
        error = "TLS read loop stalled";
        return false;
    }

    WsaScope wsa_;
    CancelToken* cancel_{nullptr};
    SOCKET sock_{INVALID_SOCKET};
    std::string host_;
    CredHandle credential_{};
    CtxtHandle context_{};
    bool credentialReady_{};
    bool contextReady_{};
    SecPkgContext_StreamSizes sizes_{};
    std::vector<unsigned char> encrypted_;
    std::string plain_;
};

struct Reply {
    int code{};
    std::string text;
};

inline bool ReadReply(TlsSocket& socket, Reply& reply, std::string& error) {
    for (int lines = 0; lines < 128; ++lines) {
        std::string line;
        if (!socket.ReadLine(line, error)) return false;
        if (line.size() < 3) {
            error = "Malformed SMTP reply";
            return false;
        }
        int code = 0;
        for (int i = 0; i < 3; ++i) {
            if (line[i] < '0' || line[i] > '9') {
                error = "Malformed SMTP reply code";
                return false;
            }
            code = code * 10 + (line[i] - '0');
        }
        if (line.size() > 3 && line[3] == '-') continue;
        reply.code = code;
        reply.text = line.size() > 4 ? line.substr(4) : std::string{};
        return true;
    }
    error = "SMTP reply has too many lines";
    return false;
}

inline bool Command(TlsSocket& socket, const std::string& command, std::initializer_list<int> expected,
                    Reply& reply, std::string& error) {
    if (!socket.Write(command + "\r\n", error)) return false;
    if (!ReadReply(socket, reply, error)) return false;
    for (const int code : expected)
        if (reply.code == code) return true;
    error = "SMTP reply " + std::to_string(reply.code) + (reply.text.empty() ? std::string{} : (": " + reply.text));
    return false;
}

inline std::string Rfc2047(std::string_view text) {
    return "=?UTF-8?B?" + Base64(text) + "?=";
}

inline std::string Rfc2822Date() {
    static constexpr const char* kWeekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const std::time_t now = std::time(nullptr);
    std::tm tmVal{};
    if (gmtime_s(&tmVal, &now) != 0) return "Thu, 01 Jan 1970 00:00:00 +0000";
    char buf[64]{};
    std::snprintf(buf, sizeof buf, "%s, %02d %s %04d %02d:%02d:%02d +0000", kWeekdays[tmVal.tm_wday % 7],
        tmVal.tm_mday, kMonths[tmVal.tm_mon % 12], tmVal.tm_year + 1900, tmVal.tm_hour, tmVal.tm_min, tmVal.tm_sec);
    return buf;
}

inline std::string NormalizeCrlf(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 32);
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) out += '\r';
        out += text[i];
    }
    return out;
}

inline std::string BuildMime(const std::string& from, const std::string& to, const std::string& subject,
                             const std::string& body) {
    std::string out;
    out.reserve(body.size() * 2 + 512);
    out += "From: <" + from + ">\r\n";
    out += "To: <" + to + ">\r\n";
    out += "Subject: " + Rfc2047(subject) + "\r\n";
    out += "Date: " + Rfc2822Date() + "\r\n";
    out += "MIME-Version: 1.0\r\n";
    out += "Content-Type: text/plain; charset=UTF-8\r\n";
    out += "Content-Transfer-Encoding: base64\r\n";
    out += "\r\n";
    const std::string encoded = Base64(NormalizeCrlf(body));
    for (std::size_t i = 0; i < encoded.size(); i += 76) out += encoded.substr(i, 76) + "\r\n";
    return out;
}

struct Mail {
    std::string host{"smtp.qq.com"};
    std::uint16_t port{465};
    std::string user;
    std::string password;
    std::string from;
    std::string to;
    std::string subject;
    std::string body;
};

inline bool SendMail(const Mail& mail, std::string& error, CancelToken* cancel = nullptr) {
    try {
        if (!IsValidSmtpHost(mail.host)) {
            error = "Invalid SMTP host";
            return false;
        }
        if (!IsValidSmtpAddress(mail.from)) {
            error = "Invalid sender email address";
            return false;
        }
        if (!IsValidSmtpAddress(mail.to)) {
            error = "Invalid recipient email address";
            return false;
        }
        TlsSocket socket(cancel);
        if (!socket.Connect(mail.host, mail.port, error)) return false;
        Reply reply;
        if (!ReadReply(socket, reply, error)) return false;
        if (reply.code != 220) {
            error = "SMTP greeting rejected: " + reply.text;
            return false;
        }
        if (!Command(socket, "EHLO localhost", {250}, reply, error)) return false;
        if (!Command(socket, "AUTH LOGIN", {334}, reply, error)) return false;
        if (!Command(socket, Base64(mail.user), {334}, reply, error)) return false;
        if (!Command(socket, Base64(mail.password), {235}, reply, error)) return false;
        if (!Command(socket, "MAIL FROM:<" + mail.from + ">", {250}, reply, error)) return false;
        if (!Command(socket, "RCPT TO:<" + mail.to + ">", {250, 251}, reply, error)) return false;
        if (!Command(socket, "DATA", {354}, reply, error)) return false;
        if (!socket.Write(BuildMime(mail.from, mail.to, mail.subject, mail.body), error)) return false;
        if (!socket.Write(".\r\n", error)) return false;
        if (!ReadReply(socket, reply, error)) return false;
        if (reply.code != 250) {
            error = "SMTP message rejected: " + reply.text;
            return false;
        }
        std::string ignored;
        socket.Write("QUIT\r\n", ignored);
        socket.Close();
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    } catch (...) {
        error = "unknown SMTP failure";
        return false;
    }
}

}  // namespace capture_notify::smtp
