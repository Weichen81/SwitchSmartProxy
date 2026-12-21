#pragma once

#include "i18n.hpp"
#include "logger.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iomanip>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace ssp {

struct CdnNode {
    std::string ip;
    std::string region;   // e.g. "HK", "JP-Tokyo", "KR-Seoul", "TW", "SG", "CN-East"
    std::string source;   // "DoH-ECS" | "Seed" | "Custom"
    int latency_ms = 9999;
    bool tls_ok = false;
    bool tested = false;
    int fail_count = 0;
    bool pinned = false;
    double throughput_mbps = 0.0;
    std::chrono::steady_clock::time_point throttled_until{};
};

struct ProxyStats {
    std::atomic<uint64_t> bytes_forwarded{0};
    std::atomic<uint64_t> active_conns{0};
    std::atomic<uint64_t> accel_conns{0};
    std::atomic<uint64_t> direct_conns{0};
    std::atomic<uint64_t> failovers{0};

    std::mutex mu;
    std::string active_node_desc = "Waiting for Switch...";

    void set_active_node(const std::string& d) {
        std::lock_guard<std::mutex> lk(mu);
        active_node_desc = d;
    }

    std::string get_active_node() {
        std::lock_guard<std::mutex> lk(mu);
        return active_node_desc;
    }
};

class NodePool {
public:
    using UpdateCb = std::function<void()>;

    void set_on_update(UpdateCb cb) {
        std::lock_guard<std::mutex> lk(cb_mu_);
        on_update_ = std::move(cb);
    }

    void load_seeds_and_file(const std::string& nodes_path) {
        std::vector<CdnNode> initial;
        std::set<std::string> seen;

        // 1. Load user/cached nodes.txt first
        std::ifstream ifs(nodes_path);
        if (ifs) {
            std::string line;
            while (std::getline(ifs, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty() || line[0] == '#') continue;
                std::istringstream iss(line);
                std::string ip, reg;
                if (iss >> ip) {
                    std::getline(iss, reg);
                    while (!reg.empty() && (reg.front() == ' ' || reg.front() == '\t')) reg.erase(reg.begin());
                    if (is_ipv4(ip) && seen.insert(ip).second) {
                        initial.push_back({ip, reg.empty() ? "Saved" : reg, "Saved"});
                    }
                }
            }
        }

        // 2. Verified a1822.d.akamai.net (Nintendo Switch d4c) fallback seeds
        struct Seed { const char* ip; const char* region; };
        const Seed seeds[] = {
            {"23.204.80.241", "HK-Nintendo"},
            {"23.204.80.239", "HK-Nintendo"},
            {"23.46.63.160",  "TW-Nintendo"},
            {"23.211.177.78", "Asia-Nintendo"},
            {"23.211.177.241","Asia-Nintendo"}
        };
        for (const auto& s : seeds) {
            if (seen.insert(s.ip).second) {
                initial.push_back({s.ip, s.region, "Seed"});
            }
        }

        {
            std::unique_lock<std::shared_mutex> lk(mu_);
            nodes_ = std::move(initial);
        }
        notify_update();
    }

    void save_to_file(const std::string& nodes_path) const {
        auto snap = snapshot();
        std::ofstream ofs(nodes_path, std::ios::trunc);
        if (!ofs) return;
        ofs << "# SwitchSmartProxy Discovered Akamai CDN Nodes (IP  Region)\n";
        for (const auto& n : snap) {
            if (!n.tested || n.tls_ok) {
                ofs << n.ip << "\t" << n.region << "\n";
            }
        }
    }

    void merge_discovered(const std::vector<CdnNode>& discovered) {
        std::unique_lock<std::shared_mutex> lk(mu_);
        std::set<std::string> seen;
        for (const auto& n : nodes_) seen.insert(n.ip);
        for (const auto& d : discovered) {
            if (is_ipv4(d.ip) && seen.insert(d.ip).second) {
                nodes_.push_back(d);
            }
        }
    }

    void replace_sorted(std::vector<CdnNode> sorted) {
        {
            std::unique_lock<std::shared_mutex> lk(mu_);
            // Preserve pinned IP if user pinned one
            std::string pinned_ip;
            for (const auto& n : nodes_) {
                if (n.pinned) { pinned_ip = n.ip; break; }
            }
            for (auto& n : sorted) {
                if (!pinned_ip.empty() && n.ip == pinned_ip) n.pinned = true;
            }
            nodes_ = std::move(sorted);
        }
        notify_update();
    }

    void set_pinned(const std::string& ip) {
        {
            std::unique_lock<std::shared_mutex> lk(mu_);
            for (auto& n : nodes_) n.pinned = (!ip.empty() && n.ip == ip);
        }
        notify_update();
    }

    void set_region_pref(const std::string& reg) {
        {
            std::unique_lock<std::shared_mutex> lk(mu_);
            region_pref_ = reg.empty() ? "AUTO" : reg;
        }
        notify_update();
    }

    std::string region_pref() const {
        std::shared_lock<std::shared_mutex> lk(mu_);
        return region_pref_;
    }

    void record_failure(const std::string& ip) {
        std::unique_lock<std::shared_mutex> lk(mu_);
        for (auto& n : nodes_) {
            if (n.ip == ip) {
                ++n.fail_count;
                break;
            }
        }
    }

    void record_success(const std::string& ip) {
        std::unique_lock<std::shared_mutex> lk(mu_);
        for (auto& n : nodes_) {
            if (n.ip == ip) {
                n.fail_count = 0;
                break;
            }
        }
    }

    // Records real download throughput for a node; demotes throttled nodes for 90s
    bool record_throughput(const std::string& ip, double mbps, uint64_t bytes) {
        if (bytes < 512 * 1024) return false;
        bool demoted = false;
        {
            std::unique_lock<std::shared_mutex> lk(mu_);
            for (auto& n : nodes_) {
                if (n.ip == ip) {
                    n.throughput_mbps = (n.throughput_mbps <= 0.0) ? mbps : (n.throughput_mbps * 0.6 + mbps * 0.4);
                    if (!n.pinned && bytes >= 2 * 1024 * 1024 && mbps < 1.0) {
                        n.throttled_until = std::chrono::steady_clock::now() + std::chrono::seconds(90);
                        ++n.fail_count;
                        demoted = true;
                    }
                    break;
                }
            }
        }
        if (demoted) {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2)
                << "[AutoSwitch] " << ip << " throttled (" << mbps << " MB/s), demoted for 90s";
            log_warn(oss.str());
        }
        return demoted;
    }

    bool is_ip_pinned(const std::string& ip) const {
        std::shared_lock<std::shared_mutex> lk(mu_);
        for (const auto& n : nodes_) {
            if (n.ip == ip) return n.pinned;
        }
        return false;
    }

    std::vector<CdnNode> snapshot() const {
        std::shared_lock<std::shared_mutex> lk(mu_);
        return nodes_;
    }

    // Returns top candidate IPs: pinned first, then preferred region, then global.
    // When balance_top_n is true and no node is pinned, rotates across the Top-3 fastest edges
    // within 40ms of #1 so Switch 2's concurrent connections bypass single-IP rate limits.
    std::vector<CdnNode> best_candidates(size_t max_count = 4, bool balance_top_n = false) const {
        std::shared_lock<std::shared_mutex> lk(mu_);
        auto now = std::chrono::steady_clock::now();
        std::vector<CdnNode> out;
        out.reserve(nodes_.size());
        bool has_pinned = false;
        for (const auto& n : nodes_) {
            if (n.pinned) { out.push_back(n); has_pinned = true; }
        }
        std::vector<CdnNode> preferred, fallback;
        for (const auto& n : nodes_) {
            if (n.pinned) continue;
            if (n.tested && !n.tls_ok) continue;
            if (region_pref_ != "AUTO" && n.region.rfind(region_pref_, 0) == 0) {
                preferred.push_back(n);
            } else {
                fallback.push_back(n);
            }
        }
        auto cmp = [&](const CdnNode& a, const CdnNode& b) {
            bool ta = (now < a.throttled_until);
            bool tb = (now < b.throttled_until);
            if (ta != tb) return !ta; // Non-throttled first
            int score_a = a.latency_ms + a.fail_count * 300;
            int score_b = b.latency_ms + b.fail_count * 300;
            return score_a < score_b;
        };
        std::stable_sort(preferred.begin(), preferred.end(), cmp);
        std::stable_sort(fallback.begin(), fallback.end(), cmp);

        std::vector<CdnNode> merged;
        merged.reserve(preferred.size() + fallback.size());
        merged.insert(merged.end(), preferred.begin(), preferred.end());
        merged.insert(merged.end(), fallback.begin(), fallback.end());

        if (balance_top_n && !has_pinned && merged.size() >= 2) {
            int best_lat = merged[0].latency_ms;
            size_t top_k = 1;
            for (size_t i = 1; i < std::min<size_t>(3, merged.size()); ++i) {
                if (now < merged[i].throttled_until) break;
                if (merged[i].latency_ms <= best_lat + 40) ++top_k;
                else break;
            }
            if (top_k > 1) {
                size_t rot = static_cast<size_t>(rr_counter_.fetch_add(1, std::memory_order_relaxed) % top_k);
                std::rotate(merged.begin(), merged.begin() + rot, merged.begin() + top_k);
            }
        }

        for (const auto& n : merged) {
            if (out.size() >= max_count) break;
            out.push_back(n);
        }
        return out;
    }

    static bool is_ipv4(const std::string& s) {
        in_addr addr{};
        return inet_pton(AF_INET, s.c_str(), &addr) == 1;
    }

private:
    mutable std::shared_mutex mu_;
    std::vector<CdnNode> nodes_;
    std::string region_pref_ = "AUTO";
    mutable std::atomic<uint64_t> rr_counter_{0};
    std::mutex cb_mu_;
    UpdateCb on_update_;

    void notify_update() {
        UpdateCb cb;
        {
            std::lock_guard<std::mutex> lk(cb_mu_);
            cb = on_update_;
        }
        if (cb) cb();
    }
};

// Discovers live Nintendo Switch 1/2 Akamai CDN edge IPs via Global DoH + EDNS Client Subnet (ECS)
// and benchmarks them with real TLS 1.2 ClientHello (SNI = atum.hac.lp1.d4c.nintendo.net)
class NodeDiscoverer {
public:
    static void discover_and_benchmark(NodePool& pool, const std::string& nodes_path) {
        log_info(TRS("[Discover] 正在通过全球多地区 DoH+ECS 实时采集任天堂 Switch 1/2 CDN 节点...",
                     "[Discover] Harvesting live Switch 1/2 Akamai CDN edges via Global DoH+ECS..."));

        struct RegionProbe {
            const char* label;
            const char* ecs_subnet;
        };
        const RegionProbe probes[] = {
            {"HK",        "203.80.96.0/24"},
            {"HK-PCCW",   "218.102.23.0/24"},
            {"JP-Tokyo",  "202.232.2.0/24"},
            {"JP-Osaka",  "210.130.1.0/24"},
            {"KR-Seoul",  "168.126.63.0/24"},
            {"TW-Taipei", "168.95.1.0/24"},
            {"SG",        "202.166.0.0/24"},
            {"CN-SH-CT",  "202.96.209.0/24"},
            {"CN-BJ-CU",  "202.106.0.0/24"},
            {"CN-GD-CM",  "211.136.192.0/24"},
            {"US-West",   "8.8.8.0/24"}
        };

        std::mutex res_mu;
        std::vector<CdnNode> found;
        std::vector<std::thread> workers;

        for (const auto& p : probes) {
            workers.emplace_back([&, p]() {
                // Query Switch 2 (a1837) and Switch 1 (a1822) via AliDNS DoH + ECS
                auto ips1 = query_doh("dns.alidns.com",
                                      "/resolve?name=atum.p01.lp1.d4c.srv.nintendo.net&type=A&edns_client_subnet=" +
                                      std::string(p.ecs_subnet));
                auto ips2 = query_doh("dns.alidns.com",
                                      "/resolve?name=atum.hac.lp1.d4c.nintendo.net&type=A&edns_client_subnet=" +
                                      std::string(p.ecs_subnet));
                std::lock_guard<std::mutex> lk(res_mu);
                for (const auto& ip : ips1) found.push_back({ip, std::string(p.label) + " (SW2)", "DoH-ECS"});
                for (const auto& ip : ips2) found.push_back({ip, std::string(p.label) + " (SW1)", "DoH-ECS"});
            });
        }
        for (auto& w : workers) if (w.joinable()) w.join();

        pool.merge_discovered(found);
        log_info(std::string(TRS("[Discover] DoH+ECS 采集完成，合并候选节点共 ", "[Discover] DoH+ECS done, total candidate pool: ")) +
                 std::to_string(pool.snapshot().size()));

        benchmark_pool(pool, nodes_path);
    }

    static void benchmark_pool(NodePool& pool, const std::string& nodes_path) {
        auto candidates = pool.snapshot();
        if (candidates.empty()) return;

        log_info(std::string(TRS("[SpeedTest] 开始并发 TLS 握手测速（共 ", "[SpeedTest] Starting concurrent TLS SNI benchmark (")) +
                 std::to_string(candidates.size()) + TRS(" 个节点）...", " nodes)..."));

        std::mutex res_mu;
        std::vector<CdnNode> tested_list;
        tested_list.reserve(candidates.size());

        const size_t max_threads = 16;
        std::atomic<size_t> idx{0};
        std::vector<std::thread> workers;
        for (size_t t = 0; t < std::min(max_threads, candidates.size()); ++t) {
            workers.emplace_back([&]() {
                while (true) {
                    size_t i = idx.fetch_add(1);
                    if (i >= candidates.size()) break;
                    CdnNode node = candidates[i];
                    probe_tls_sni(node, "atum.hac.lp1.d4c.nintendo.net", 2000);
                    std::lock_guard<std::mutex> lk(res_mu);
                    tested_list.push_back(std::move(node));
                }
            });
        }
        for (auto& w : workers) if (w.joinable()) w.join();

        std::sort(tested_list.begin(), tested_list.end(), [](const CdnNode& a, const CdnNode& b) {
            if (a.tls_ok != b.tls_ok) return a.tls_ok > b.tls_ok;
            return a.latency_ms < b.latency_ms;
        });

        int ok_count = 0;
        for (const auto& n : tested_list) if (n.tls_ok) ++ok_count;

        pool.replace_sorted(tested_list);
        pool.save_to_file(nodes_path);

        std::ostringstream oss;
        oss << TRS("[SpeedTest] 测速完成！可用 TLS 节点 ", "[SpeedTest] Done! Healthy TLS nodes: ")
            << ok_count << "/" << tested_list.size();
        log_info(oss.str());

        for (size_t i = 0; i < std::min<size_t>(tested_list.size(), 5); ++i) {
            if (!tested_list[i].tls_ok) break;
            std::ostringstream row;
            row << "  #" << (i + 1) << " " << std::left << std::setw(16) << tested_list[i].ip
                << " " << std::setw(4) << tested_list[i].latency_ms << " ms  (" << tested_list[i].region << ")";
            log_info(row.str());
        }
    }

    // Builds a minimal valid TLS 1.2 ClientHello with SNI extension and verifies ServerHello (0x16 0x03)
    static void probe_tls_sni(CdnNode& node, const std::string& sni, int timeout_ms) {
        node.tested = true;
        node.tls_ok = false;
        node.latency_ms = 9999;

        auto t0 = std::chrono::steady_clock::now();
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return;

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(443);
        if (inet_pton(AF_INET, node.ip.c_str(), &addr.sin_addr) != 1) {
            closesocket(s);
            return;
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
            return;
        }
        int so_err = 0; int so_len = sizeof(so_err);
        getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &so_len);
        if (so_err != 0) {
            closesocket(s);
            return;
        }

        nb = 0;
        ioctlsocket(s, FIONBIO, &nb);
        DWORD to = static_cast<DWORD>(timeout_ms);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));

        auto hello = build_tls_client_hello(sni);
        if (send(s, reinterpret_cast<const char*>(hello.data()), static_cast<int>(hello.size()), 0) <= 0) {
            closesocket(s);
            return;
        }

        uint8_t resp[64]{};
        int n = recv(s, reinterpret_cast<char*>(resp), sizeof(resp), 0);
        closesocket(s);

        // TLS Handshake record (0x16) + TLS version (0x03 0x01..0x04) + ServerHello (0x02)
        if (n >= 6 && resp[0] == 0x16 && resp[1] == 0x03 && resp[5] == 0x02) {
            auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
            node.latency_ms = static_cast<int>(std::max<long long>(1, dt));
            node.tls_ok = true;
            node.fail_count = 0;
        }
    }

private:
    static std::vector<uint8_t> build_tls_client_hello(const std::string& host) {
        std::vector<uint8_t> ext;
        // SNI extension (0x0000)
        uint16_t host_len = static_cast<uint16_t>(host.size());
        uint16_t list_len = host_len + 3;
        uint16_t ext_len = list_len + 2;
        ext.push_back(0x00); ext.push_back(0x00);
        ext.push_back(static_cast<uint8_t>(ext_len >> 8)); ext.push_back(static_cast<uint8_t>(ext_len & 0xFF));
        ext.push_back(static_cast<uint8_t>(list_len >> 8)); ext.push_back(static_cast<uint8_t>(list_len & 0xFF));
        ext.push_back(0x00); // host_name
        ext.push_back(static_cast<uint8_t>(host_len >> 8)); ext.push_back(static_cast<uint8_t>(host_len & 0xFF));
        ext.insert(ext.end(), host.begin(), host.end());

        // Supported groups (secp256r1, x25519)
        const uint8_t groups[] = {0x00,0x0a, 0x00,0x06, 0x00,0x04, 0x00,0x1d, 0x00,0x17};
        ext.insert(ext.end(), std::begin(groups), std::end(groups));
        // EC point formats
        const uint8_t ec_fmt[] = {0x00,0x0b, 0x00,0x02, 0x01,0x00};
        ext.insert(ext.end(), std::begin(ec_fmt), std::end(ec_fmt));
        // Signature algorithms
        const uint8_t sig_algs[] = {0x00,0x0d, 0x00,0x08, 0x00,0x06, 0x04,0x03, 0x04,0x01, 0x05,0x01};
        ext.insert(ext.end(), std::begin(sig_algs), std::end(sig_algs));

        std::vector<uint8_t> body;
        body.push_back(0x03); body.push_back(0x03); // TLS 1.2
        for (int i = 0; i < 32; ++i) body.push_back(static_cast<uint8_t>((i * 37 + 11) & 0xFF)); // Random
        body.push_back(0x00); // Session ID length = 0
        // Cipher suites
        const uint8_t ciphers[] = {
            0x00, 0x0c,
            0xc0, 0x2f, // TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256
            0xc0, 0x30, // TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384
            0xc0, 0x2b, // TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256
            0xcc, 0xa8, // TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256
            0x00, 0x9c, // TLS_RSA_WITH_AES_128_GCM_SHA256
            0x00, 0x2f  // TLS_RSA_WITH_AES_128_CBC_SHA
        };
        body.insert(body.end(), std::begin(ciphers), std::end(ciphers));
        body.push_back(0x01); body.push_back(0x00); // Compression: null
        uint16_t exts_total = static_cast<uint16_t>(ext.size());
        body.push_back(static_cast<uint8_t>(exts_total >> 8));
        body.push_back(static_cast<uint8_t>(exts_total & 0xFF));
        body.insert(body.end(), ext.begin(), ext.end());

        std::vector<uint8_t> hs;
        hs.push_back(0x01); // ClientHello
        uint32_t blen = static_cast<uint32_t>(body.size());
        hs.push_back(static_cast<uint8_t>((blen >> 16) & 0xFF));
        hs.push_back(static_cast<uint8_t>((blen >> 8) & 0xFF));
        hs.push_back(static_cast<uint8_t>(blen & 0xFF));
        hs.insert(hs.end(), body.begin(), body.end());

        std::vector<uint8_t> rec;
        rec.push_back(0x16); rec.push_back(0x03); rec.push_back(0x01);
        uint16_t rlen = static_cast<uint16_t>(hs.size());
        rec.push_back(static_cast<uint8_t>(rlen >> 8));
        rec.push_back(static_cast<uint8_t>(rlen & 0xFF));
        rec.insert(rec.end(), hs.begin(), hs.end());
        return rec;
    }

    static std::vector<std::string> query_doh(const std::string& host, const std::string& path) {
        std::vector<std::string> ips;
        std::wstring whost(host.begin(), host.end());
        std::wstring wpath(path.begin(), path.end());

        HINTERNET h_sess = WinHttpOpen(L"SwitchSmartProxy/0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!h_sess) return ips;
        WinHttpSetTimeouts(h_sess, 1500, 1500, 1500, 1500);

        HINTERNET h_conn = WinHttpConnect(h_sess, whost.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (!h_conn) { WinHttpCloseHandle(h_sess); return ips; }

        HINTERNET h_req = WinHttpOpenRequest(h_conn, L"GET", wpath.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE);
        if (!h_req) { WinHttpCloseHandle(h_conn); WinHttpCloseHandle(h_sess); return ips; }

        WinHttpAddRequestHeaders(h_req, L"Accept: application/dns-json\r\n", static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD);

        std::string json;
        if (WinHttpSendRequest(h_req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
            WinHttpReceiveResponse(h_req, nullptr)) {
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(h_req, &avail) && avail > 0) {
                std::string chunk(avail, '\0');
                DWORD read = 0;
                if (WinHttpReadData(h_req, chunk.data(), avail, &read) && read > 0) {
                    json.append(chunk.data(), read);
                }
                if (json.size() > 65536) break;
            }
        }
        WinHttpCloseHandle(h_req);
        WinHttpCloseHandle(h_conn);
        WinHttpCloseHandle(h_sess);

        // Extract "data":"x.x.x.x" IPv4 answers from DoH JSON
        size_t pos = 0;
        while ((pos = json.find("\"data\"", pos)) != std::string::npos) {
            size_t colon = json.find(':', pos + 6);
            if (colon == std::string::npos) break;
            size_t q1 = json.find('"', colon + 1);
            if (q1 == std::string::npos) break;
            size_t q2 = json.find('"', q1 + 1);
            if (q2 == std::string::npos) break;
            std::string val = json.substr(q1 + 1, q2 - q1 - 1);
            if (NodePool::is_ipv4(val)) ips.push_back(val);
            pos = q2 + 1;
        }
        return ips;
    }
};

} // namespace ssp
