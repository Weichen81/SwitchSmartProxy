#pragma once

#include "domains.hpp"
#include "http_connect_proxy.hpp"
#include "i18n.hpp"
#include "logger.hpp"
#include "node_discovery.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace ssp {

enum class DnsMode : int {
    Off = 0,
    DirectDns = 1,   // UDP:53 only -> returns fastest Akamai IP directly (zero PC data relay)
    DnsSniRelay = 2  // UDP:53 + TCP:443 -> returns LAN IP and relays TLS SNI through PC
};

// Optional Built-in UDP DNS (:53) with Direct Smart-DNS or L4 TLS-SNI Transparent Proxy (:443)
class SwitchDnsSniServer {
public:
    SwitchDnsSniServer(std::string lan_ip, uint16_t dns_port, uint16_t sni_port,
                       std::string upstream_dns, DomainRouter& router, NodePool& pool, ProxyStats& stats)
        : lan_ip_(std::move(lan_ip)), dns_port_(dns_port), sni_port_(sni_port),
          upstream_dns_(std::move(upstream_dns)), router_(router), pool_(pool), stats_(stats) {}

    ~SwitchDnsSniServer() { stop(); }

    bool start(DnsMode mode) {
        stop();
        if (mode == DnsMode::Off) return true;
        mode_ = mode;

        // 1. Bind UDP DNS :53
        dns_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (dns_sock_ == INVALID_SOCKET) return false;
        sockaddr_in daddr{};
        daddr.sin_family = AF_INET;
        daddr.sin_addr.s_addr = INADDR_ANY;
        daddr.sin_port = htons(dns_port_);
        if (bind(dns_sock_, reinterpret_cast<sockaddr*>(&daddr), sizeof(daddr)) != 0) {
            closesocket(dns_sock_);
            dns_sock_ = INVALID_SOCKET;
            mode_ = DnsMode::Off;
            return false;
        }

        // 2. Bind TCP TLS-SNI :443 only in DnsSniRelay mode
        if (mode_ == DnsMode::DnsSniRelay) {
            sni_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (sni_sock_ == INVALID_SOCKET) {
                closesocket(dns_sock_);
                dns_sock_ = INVALID_SOCKET;
                mode_ = DnsMode::Off;
                return false;
            }
            int opt = 1;
            setsockopt(sni_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
            sockaddr_in saddr{};
            saddr.sin_family = AF_INET;
            saddr.sin_addr.s_addr = INADDR_ANY;
            saddr.sin_port = htons(sni_port_);
            if (bind(sni_sock_, reinterpret_cast<sockaddr*>(&saddr), sizeof(saddr)) != 0 ||
                listen(sni_sock_, SOMAXCONN) != 0) {
                closesocket(sni_sock_); sni_sock_ = INVALID_SOCKET;
                closesocket(dns_sock_); dns_sock_ = INVALID_SOCKET;
                mode_ = DnsMode::Off;
                return false;
            }
        }

        running_ = true;
        dns_thread_ = std::thread([this]() { dns_loop(); });
        if (mode_ == DnsMode::DnsSniRelay) {
            sni_thread_ = std::thread([this]() { sni_accept_loop(); });
        }
        return true;
    }

    void stop() {
        running_ = false;
        mode_ = DnsMode::Off;
        if (dns_sock_ != INVALID_SOCKET) { closesocket(dns_sock_); dns_sock_ = INVALID_SOCKET; }
        if (sni_sock_ != INVALID_SOCKET) { closesocket(sni_sock_); sni_sock_ = INVALID_SOCKET; }
        if (dns_thread_.joinable()) dns_thread_.join();
        if (sni_thread_.joinable()) sni_thread_.join();
    }

    bool is_running() const { return running_.load(); }
    DnsMode current_mode() const { return mode_.load(); }

private:
    std::string lan_ip_;
    uint16_t dns_port_;
    uint16_t sni_port_;
    std::string upstream_dns_;
    DomainRouter& router_;
    NodePool& pool_;
    ProxyStats& stats_;

    SOCKET dns_sock_ = INVALID_SOCKET;
    SOCKET sni_sock_ = INVALID_SOCKET;
    std::atomic<bool> running_{false};
    std::atomic<DnsMode> mode_{DnsMode::Off};
    std::thread dns_thread_;
    std::thread sni_thread_;

    static bool parse_dns_qname(const uint8_t* pkt, int len, std::string& qname, uint16_t& qtype, int& qend) {
        if (len < 12) return false;
        int pos = 12;
        qname.clear();
        while (pos < len) {
            uint8_t lab = pkt[pos++];
            if (lab == 0) break;
            if ((lab & 0xC0) != 0 || pos + lab > len) return false;
            if (!qname.empty()) qname.push_back('.');
            qname.append(reinterpret_cast<const char*>(pkt + pos), lab);
            pos += lab;
        }
        if (pos + 4 > len) return false;
        qtype = static_cast<uint16_t>((pkt[pos] << 8) | pkt[pos + 1]);
        qend = pos + 4;
        return !qname.empty();
    }

    void dns_loop() {
        uint8_t buf[1500];
        while (running_) {
            sockaddr_in from{};
            int flen = sizeof(from);
            int n = recvfrom(dns_sock_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                             reinterpret_cast<sockaddr*>(&from), &flen);
            if (n <= 0) {
                if (!running_) break;
                continue;
            }
            std::string qname;
            uint16_t qtype = 0;
            int qend = 0;
            if (!parse_dns_qname(buf, n, qname, qtype, qend)) continue;

            if (qtype == 1 && router_.should_accelerate(qname)) {
                std::string target_ip = lan_ip_;
                std::string target_note = "LAN-Relay";
                if (mode_.load() == DnsMode::DirectDns) {
                    auto best = pool_.best_candidates(1);
                    if (!best.empty()) {
                        target_ip = best[0].ip;
                        target_note = best[0].region + ", Direct";
                        stats_.set_active_node(best[0].ip + " (" + best[0].region + " Direct)");
                    }
                }
                in_addr ip{};
                if (inet_pton(AF_INET, target_ip.c_str(), &ip) == 1) {
                    std::vector<uint8_t> resp(buf, buf + qend);
                    resp[2] = 0x81; resp[3] = 0x80; // Standard query response, no error
                    resp[6] = 0x00; resp[7] = 0x01; // 1 answer
                    resp[8] = 0x00; resp[9] = 0x00;
                    resp[10] = 0x00; resp[11] = 0x00;
                    // Answer: pointer to offset 12, Type A, Class IN, TTL 30s (0x1E), RDLEN 4, IPv4
                    const uint8_t ans[] = {0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x04};
                    resp.insert(resp.end(), std::begin(ans), std::end(ans));
                    const uint8_t* ipb = reinterpret_cast<const uint8_t*>(&ip.s_addr);
                    resp.insert(resp.end(), ipb, ipb + 4);
                    sendto(dns_sock_, reinterpret_cast<const char*>(resp.data()),
                           static_cast<int>(resp.size()), 0, reinterpret_cast<sockaddr*>(&from), flen);
                    log_info("[DNS] " + qname + " -> " + target_ip + " (" + target_note + ", TTL 30s)");
                    continue;
                }
            }

            // Log non-accelerated Nintendo/CDN queries so Switch 2 download domains are visible
            if (qtype == 1 && (qname.find("nintendo") != std::string::npos ||
                               qname.find("akamai") != std::string::npos ||
                               qname.find("fastly") != std::string::npos ||
                               qname.find("cdn") != std::string::npos)) {
                log_info("[DNS-Pass] " + qname);
            }

            // Forward non-hijacked DNS query to upstream DNS
            std::vector<uint8_t> req_copy(buf, buf + n);
            std::thread([this, req_copy = std::move(req_copy), from, flen]() {
                SOCKET us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                if (us == INVALID_SOCKET) return;
                DWORD to = 2500;
                setsockopt(us, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
                sockaddr_in uaddr{};
                uaddr.sin_family = AF_INET;
                uaddr.sin_port = htons(53);
                inet_pton(AF_INET, upstream_dns_.c_str(), &uaddr.sin_addr);
                sendto(us, reinterpret_cast<const char*>(req_copy.data()),
                       static_cast<int>(req_copy.size()), 0, reinterpret_cast<sockaddr*>(&uaddr), sizeof(uaddr));
                uint8_t rbuf[1500];
                int rn = recvfrom(us, reinterpret_cast<char*>(rbuf), sizeof(rbuf), 0, nullptr, nullptr);
                closesocket(us);
                if (rn > 0 && dns_sock_ != INVALID_SOCKET) {
                    sendto(dns_sock_, reinterpret_cast<const char*>(rbuf), rn, 0,
                           reinterpret_cast<const sockaddr*>(&from), flen);
                }
            }).detach();
        }
    }

    // Extract plaintext SNI hostname from TLS ClientHello without decrypting anything
    static std::string extract_tls_sni(const uint8_t* data, size_t len) {
        if (len < 43 || data[0] != 0x16) return {}; // Not TLS Handshake
        size_t pos = 5;
        if (pos + 4 > len || data[pos] != 0x01) return {}; // Not ClientHello
        pos += 4; // handshake type + 3-byte length
        pos += 2 + 32; // version + random
        if (pos >= len) return {};
        pos += 1 + data[pos]; // session ID
        if (pos + 2 > len) return {};
        uint16_t cipher_len = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
        pos += 2 + cipher_len;
        if (pos >= len) return {};
        pos += 1 + data[pos]; // compression methods
        if (pos + 2 > len) return {};
        uint16_t ext_len = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
        pos += 2;
        size_t ext_end = std::min(len, pos + ext_len);
        while (pos + 4 <= ext_end) {
            uint16_t etype = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
            uint16_t elen = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
            pos += 4;
            if (pos + elen > ext_end) break;
            if (etype == 0x0000 && elen >= 5) { // server_name
                size_t p = pos + 2; // skip list length
                if (data[p] == 0x00) {
                    uint16_t nlen = static_cast<uint16_t>((data[p + 1] << 8) | data[p + 2]);
                    if (p + 3 + nlen <= pos + elen) {
                        return std::string(reinterpret_cast<const char*>(data + p + 3), nlen);
                    }
                }
            }
            pos += elen;
        }
        return {};
    }

    void sni_accept_loop() {
        while (running_) {
            sockaddr_in caddr{};
            int clen = sizeof(caddr);
            SOCKET cs = accept(sni_sock_, reinterpret_cast<sockaddr*>(&caddr), &clen);
            if (cs == INVALID_SOCKET) {
                if (!running_) break;
                continue;
            }
            int nodelay = 1;
            setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
            std::thread([this, cs]() {
                stats_.active_conns.fetch_add(1, std::memory_order_relaxed);
                handle_sni_client(cs);
                closesocket(cs);
                stats_.active_conns.fetch_sub(1, std::memory_order_relaxed);
            }).detach();
        }
    }

    void handle_sni_client(SOCKET cs) {
        DWORD to = 10000;
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));

        uint8_t first[4096];
        int n = recv(cs, reinterpret_cast<char*>(first), sizeof(first), 0);
        if (n <= 0) return;

        std::string sni = extract_tls_sni(first, static_cast<size_t>(n));
        if (sni.empty()) return;

        SOCKET up = INVALID_SOCKET;
        std::string chosen_ip, chosen_region;
        if (router_.should_accelerate(sni)) {
            auto cands = pool_.best_candidates(4, true);
            for (size_t i = 0; i < cands.size(); ++i) {
                up = connect_tcp_timeout(cands[i].ip, 443, 2500);
                if (up != INVALID_SOCKET) {
                    pool_.record_success(cands[i].ip);
                    chosen_ip = cands[i].ip;
                    chosen_region = cands[i].region;
                    if (i > 0) stats_.failovers.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                pool_.record_failure(cands[i].ip);
            }
        }
        if (up == INVALID_SOCKET) {
            up = connect_host_direct(sni, 443, 4000);
            chosen_ip = "DIRECT";
            chosen_region = "Direct";
        }
        if (up == INVALID_SOCKET) return;

        if (chosen_ip != "DIRECT") {
            stats_.accel_conns.fetch_add(1, std::memory_order_relaxed);
            stats_.set_active_node(chosen_ip + " (" + chosen_region + ")");
            log_info("[SNI-443] " + sni + " -> " + chosen_ip + " (" + chosen_region + ")");
        } else {
            stats_.direct_conns.fetch_add(1, std::memory_order_relaxed);
        }

        DWORD zero = 0;
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&zero), sizeof(zero));

        if (send_all_sock(up, reinterpret_cast<const char*>(first), static_cast<size_t>(n))) {
            relay_bidirectional(cs, up, running_, stats_, &pool_, chosen_ip);
        }
        closesocket(up);
    }
};

} // namespace ssp
