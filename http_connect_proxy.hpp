#pragma once

#include "domains.hpp"
#include "i18n.hpp"
#include "logger.hpp"
#include "node_discovery.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <cstdint>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace ssp {

inline bool send_all_sock(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, static_cast<int>(len - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

inline SOCKET connect_tcp_timeout(const std::string& ip, uint16_t port, int timeout_ms) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        closesocket(s);
        return INVALID_SOCKET;
    }

    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));

    fd_set wfds, efds;
    FD_ZERO(&wfds); FD_ZERO(&efds);
    FD_SET(s, &wfds); FD_SET(s, &efds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int sel = select(0, nullptr, &wfds, &efds, &tv);
    if (sel <= 0 || FD_ISSET(s, &efds) || !FD_ISSET(s, &wfds)) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    int so_err = 0; int so_len = sizeof(so_err);
    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &so_len);
    if (so_err != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }

    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    int buf = 512 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
    return s;
}

inline SOCKET connect_host_direct(const std::string& host, uint16_t port, int timeout_ms) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    std::string port_s = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) {
        return INVALID_SOCKET;
    }
    SOCKET out = INVALID_SOCKET;
    for (auto* p = res; p; p = p->ai_next) {
        auto* sin = reinterpret_cast<sockaddr_in*>(p->ai_addr);
        char ipbuf[64]{};
        if (inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf))) {
            out = connect_tcp_timeout(ipbuf, port, timeout_ms);
            if (out != INVALID_SOCKET) break;
        }
    }
    freeaddrinfo(res);
    return out;
}

inline void relay_bidirectional(SOCKET client_sock, SOCKET upstream_sock,
                                std::atomic<bool>& running, ProxyStats& stats,
                                NodePool* pool = nullptr, const std::string& node_ip = {}) {
    auto t0 = std::chrono::steady_clock::now();
    std::atomic<uint64_t> dl_bytes{0};
    std::atomic<bool> abort_slow{false};

    auto pump = [&](SOCKET src, SOCKET dst, bool count_dl) {
        std::vector<char> buf(131072);
        auto last_check = t0;
        uint64_t win_bytes = 0;
        while (running.load(std::memory_order_relaxed) && !abort_slow.load(std::memory_order_relaxed)) {
            int n = recv(src, buf.data(), static_cast<int>(buf.size()), 0);
            if (n <= 0) break;
            if (!send_all_sock(dst, buf.data(), static_cast<size_t>(n))) break;
            if (count_dl) {
                stats.bytes_forwarded.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
                uint64_t tot = dl_bytes.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed) + static_cast<uint64_t>(n);
                win_bytes += static_cast<uint64_t>(n);
                if (pool && !node_ip.empty() && node_ip != "DIRECT") {
                    auto now = std::chrono::steady_clock::now();
                    auto win_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_check).count();
                    if (win_ms >= 8000) {
                        double win_mbps = (static_cast<double>(win_bytes) / (1024.0 * 1024.0)) / (static_cast<double>(win_ms) / 1000.0);
                        last_check = now;
                        win_bytes = 0;
                        if (tot >= 2 * 1024 * 1024 && win_mbps < 1.0 && !pool->is_ip_pinned(node_ip)) {
                            pool->record_throughput(node_ip, win_mbps, tot);
                            abort_slow = true;
                            shutdown(client_sock, SD_BOTH);
                            shutdown(upstream_sock, SD_BOTH);
                            break;
                        }
                    }
                }
            }
        }
        shutdown(dst, SD_SEND);
    };

    std::thread t_up(pump, client_sock, upstream_sock, false);
    pump(upstream_sock, client_sock, true);
    if (t_up.joinable()) t_up.join();

    if (pool && !node_ip.empty() && node_ip != "DIRECT" && !abort_slow.load()) {
        uint64_t tot = dl_bytes.load();
        double secs = std::max(0.1, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        pool->record_throughput(node_ip, (static_cast<double>(tot) / (1024.0 * 1024.0)) / secs, tot);
    }
}

// Native Switch 1/2 HTTP & HTTPS CONNECT Proxy (Default port 8080, zero DNS/port conflicts)
class HttpConnectProxy {
public:
    HttpConnectProxy(uint16_t port, DomainRouter& router, NodePool& pool, ProxyStats& stats)
        : port_(port), router_(router), pool_(pool), stats_(stats) {}

    ~HttpConnectProxy() { stop(); }

    bool start_async() {
        listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_sock_ == INVALID_SOCKET) return false;

        int opt = 1;
        setsockopt(listen_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(port_);

        if (bind(listen_sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listen_sock_, SOMAXCONN) != 0) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
            return false;
        }

        running_ = true;
        accept_thread_ = std::thread([this]() { accept_loop(); });
        return true;
    }

    void stop() {
        running_ = false;
        if (listen_sock_ != INVALID_SOCKET) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
        if (accept_thread_.joinable()) accept_thread_.join();
    }

    bool is_running() const { return running_.load(); }
    uint16_t port() const { return port_; }

private:
    uint16_t port_;
    DomainRouter& router_;
    NodePool& pool_;
    ProxyStats& stats_;
    SOCKET listen_sock_ = INVALID_SOCKET;
    std::atomic<bool> running_{false};
    std::thread accept_thread_;

    void accept_loop() {
        while (running_) {
            sockaddr_in caddr{};
            int clen = sizeof(caddr);
            SOCKET cs = accept(listen_sock_, reinterpret_cast<sockaddr*>(&caddr), &clen);
            if (cs == INVALID_SOCKET) {
                if (!running_) break;
                continue;
            }
            int nodelay = 1;
            setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
            std::thread([this, cs]() {
                stats_.active_conns.fetch_add(1, std::memory_order_relaxed);
                handle_client(cs);
                closesocket(cs);
                stats_.active_conns.fetch_sub(1, std::memory_order_relaxed);
            }).detach();
        }
    }

    SOCKET connect_upstream_for(const std::string& host, uint16_t port, bool& out_accel, std::string& out_ip, std::string& out_region) {
        out_accel = router_.should_accelerate(host);
        if (out_accel) {
            auto cands = pool_.best_candidates(4, true);
            for (size_t i = 0; i < cands.size(); ++i) {
                SOCKET s = connect_tcp_timeout(cands[i].ip, port, 2500);
                if (s != INVALID_SOCKET) {
                    pool_.record_success(cands[i].ip);
                    out_ip = cands[i].ip;
                    out_region = cands[i].region;
                    if (i > 0) stats_.failovers.fetch_add(1, std::memory_order_relaxed);
                    return s;
                }
                pool_.record_failure(cands[i].ip);
            }
        }
        // Fallback to direct DNS resolution if non-CDN or all CDN candidates failed
        out_accel = false;
        out_ip = "DIRECT";
        out_region = "Direct";
        return connect_host_direct(host, port, 4000);
    }

    void handle_client(SOCKET cs) {
        DWORD tv = 15000;
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));

        std::string req_buf;
        char tmp[8192];
        size_t hdr_end = std::string::npos;
        while ((hdr_end = req_buf.find("\r\n\r\n")) == std::string::npos) {
            if (req_buf.size() > 65536) return;
            int n = recv(cs, tmp, sizeof(tmp), 0);
            if (n <= 0) return;
            req_buf.append(tmp, static_cast<size_t>(n));
        }

        // Remove short read timeout once headers are parsed so long TLS streams stay open
        DWORD stream_to = 60000;
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&stream_to), sizeof(stream_to));

        std::string first_line = req_buf.substr(0, req_buf.find("\r\n"));
        std::istringstream fl(first_line);
        std::string method, target, version;
        if (!(fl >> method >> target >> version)) return;

        if (method == "CONNECT") {
            std::string host = target;
            uint16_t port = 443;
            size_t colon = target.rfind(':');
            if (colon != std::string::npos) {
                host = target.substr(0, colon);
                try { port = static_cast<uint16_t>(std::stoi(target.substr(colon + 1))); } catch (...) {}
            }

            bool accel = false;
            std::string chosen_ip, chosen_region;
            SOCKET up = connect_upstream_for(host, port, accel, chosen_ip, chosen_region);
            if (up == INVALID_SOCKET) {
                const char* err = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                send_all_sock(cs, err, strlen(err));
                return;
            }

            const char* ok = "HTTP/1.1 200 Connection Established\r\n\r\n";
            if (!send_all_sock(cs, ok, strlen(ok))) {
                closesocket(up);
                return;
            }

            if (accel) {
                stats_.accel_conns.fetch_add(1, std::memory_order_relaxed);
                stats_.set_active_node(chosen_ip + " (" + chosen_region + ")");
                log_info("[Proxy-CDN] CONNECT " + host + ":" + std::to_string(port) +
                         " -> " + chosen_ip + " (" + chosen_region + ")");
            } else {
                stats_.direct_conns.fetch_add(1, std::memory_order_relaxed);
                log_info("[Proxy-Direct] CONNECT " + host + ":" + std::to_string(port));
            }

            // Forward any leftover bytes after \r\n\r\n
            if (req_buf.size() > hdr_end + 4) {
                send_all_sock(up, req_buf.data() + hdr_end + 4, req_buf.size() - (hdr_end + 4));
            }

            relay_bidirectional(cs, up, running_, stats_, &pool_, chosen_ip);
            closesocket(up);
            return;
        }

        // Plain HTTP proxy request (e.g. GET http://ctest.cdn.nintendo.net/ HTTP/1.1)
        std::string host;
        uint16_t port = 80;
        std::string path = target;
        if (target.rfind("http://", 0) == 0) {
            std::string rest = target.substr(7);
            size_t slash = rest.find('/');
            std::string hostport = (slash != std::string::npos) ? rest.substr(0, slash) : rest;
            path = (slash != std::string::npos) ? rest.substr(slash) : "/";
            size_t colon = hostport.find(':');
            if (colon != std::string::npos) {
                host = hostport.substr(0, colon);
                try { port = static_cast<uint16_t>(std::stoi(hostport.substr(colon + 1))); } catch (...) {}
            } else {
                host = hostport;
            }
        }
        if (host.empty()) return;

        bool accel = false;
        std::string chosen_ip, chosen_region;
        SOCKET up = connect_upstream_for(host, port, accel, chosen_ip, chosen_region);
        if (up == INVALID_SOCKET) {
            const char* err = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all_sock(cs, err, strlen(err));
            return;
        }

        if (accel) {
            stats_.accel_conns.fetch_add(1, std::memory_order_relaxed);
            stats_.set_active_node(chosen_ip + " (" + chosen_region + ")");
            log_info("[Proxy-HTTP] " + method + " " + host + path + " -> " + chosen_ip);
        } else {
            stats_.direct_conns.fetch_add(1, std::memory_order_relaxed);
        }

        // Rewrite request line from absolute URL to relative path
        std::string rewritten = method + " " + path + " " + version + req_buf.substr(req_buf.find("\r\n"));
        if (send_all_sock(up, rewritten.data(), rewritten.size())) {
            relay_bidirectional(cs, up, running_, stats_);
        }
        closesocket(up);
    }
};

} // namespace ssp
