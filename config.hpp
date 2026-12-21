#pragma once

#include "i18n.hpp"
#include "logger.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace ssp {

struct AppConfig {
    uint16_t proxy_port = 8080;
    int dns_mode = 0; // 0 = Proxy Only, 1 = Smart DNS Direct (UDP:53), 2 = DNS:53 + SNI:443 Relay
    uint16_t dns_port = 53;
    uint16_t sni_port = 443;
    std::string upstream_dns = "223.5.5.5";
    std::string language = "auto"; // auto | zh | en
    std::string region_pref = "AUTO"; // AUTO | HK | JP | KR | TW | SG | US
    bool auto_discover_on_start = true;
    bool verbose = true;
};

class AppConfigManager {
public:
    static std::string exe_dir() {
        char buf[MAX_PATH]{};
        DWORD len = GetModuleFileNameA(nullptr, buf, MAX_PATH);
        std::string p(buf, len);
        size_t pos = p.find_last_of("\\/");
        return (pos != std::string::npos) ? p.substr(0, pos) : ".";
    }

    static std::string default_config_path() { return exe_dir() + "\\config.ini"; }
    static std::string default_domains_path() { return exe_dir() + "\\domains.txt"; }
    static std::string default_nodes_path() { return exe_dir() + "\\nodes.txt"; }

    static bool is_admin() {
        BOOL admin = FALSE;
        PSID group = nullptr;
        SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
        if (AllocateAndInitializeSid(&nt_auth, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                     DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &group)) {
            CheckTokenMembership(nullptr, group, &admin);
            FreeSid(group);
        }
        return admin != FALSE;
    }

    static std::string detect_lan_ip() {
        ULONG buf_len = 16384;
        std::vector<uint8_t> buf(buf_len);
        ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
                                         nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
        if (ret == ERROR_BUFFER_OVERFLOW) {
            buf.resize(buf_len);
            ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
                                       nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
        }
        if (ret != NO_ERROR) return "127.0.0.1";

        std::string fallback = "127.0.0.1";
        for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* ua = a->FirstUnicastAddress; ua; ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
                auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
                char ipbuf[64]{};
                if (!inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf))) continue;
                std::string ip(ipbuf);
                if (ip.rfind("169.254.", 0) == 0) continue;
                if (ip.rfind("192.168.", 0) == 0 || ip.rfind("10.", 0) == 0 || ip.rfind("172.", 0) == 0) {
                    if (a->FirstGatewayAddress != nullptr) return ip;
                    if (fallback == "127.0.0.1") fallback = ip;
                }
            }
        }
        return fallback;
    }

    // Read-only detection of the active LAN NIC's original IPv4 DNS server (does not modify PC NIC DNS)
    static bool detect_original_dns(const std::string& lan_ip, std::string& out_upstream_dns) {
        ULONG buf_len = 16384;
        std::vector<uint8_t> buf(buf_len);
        ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr,
                                         reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
        if (ret == ERROR_BUFFER_OVERFLOW) {
            buf.resize(buf_len);
            ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr,
                                       reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
        }
        if (ret != NO_ERROR) return false;

        for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
            bool ip_match = false;
            for (auto* ua = a->FirstUnicastAddress; ua; ua = ua->Next) {
                if (ua->Address.lpSockaddr && ua->Address.lpSockaddr->sa_family == AF_INET) {
                    auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
                    char ipbuf[64]{};
                    if (inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf)) && lan_ip == ipbuf) {
                        ip_match = true;
                        break;
                    }
                }
            }
            if (!ip_match) continue;
            for (auto* da = a->FirstDnsServerAddress; da; da = da->Next) {
                if (da->Address.lpSockaddr && da->Address.lpSockaddr->sa_family == AF_INET) {
                    auto* sin = reinterpret_cast<sockaddr_in*>(da->Address.lpSockaddr);
                    char ipbuf[64]{};
                    if (inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf))) {
                        std::string dns(ipbuf);
                        if (dns != lan_ip && dns != "127.0.0.1") {
                            out_upstream_dns = dns;
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    }

    static bool load(const std::string& path, AppConfig& cfg) {
        std::ifstream ifs(path);
        if (!ifs) return false;
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#' || line[0] == ';') continue;
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq);
            std::string v = line.substr(eq + 1);
            if (k == "proxy_port") { try { cfg.proxy_port = static_cast<uint16_t>(std::stoi(v)); } catch (...) {} }
            else if (k == "dns_mode") { try { cfg.dns_mode = std::stoi(v); } catch (...) {} }
            else if (k == "enable_dns_sni") cfg.dns_mode = (v == "1" || v == "true") ? 2 : 0;
            else if (k == "dns_port") { try { cfg.dns_port = static_cast<uint16_t>(std::stoi(v)); } catch (...) {} }
            else if (k == "sni_port") { try { cfg.sni_port = static_cast<uint16_t>(std::stoi(v)); } catch (...) {} }
            else if (k == "upstream_dns" && !v.empty()) cfg.upstream_dns = v;
            else if (k == "language" && !v.empty()) cfg.language = v;
            else if (k == "region_pref" && !v.empty()) cfg.region_pref = v;
            else if (k == "auto_discover_on_start") cfg.auto_discover_on_start = (v == "1" || v == "true");
            else if (k == "verbose") cfg.verbose = (v == "1" || v == "true");
        }
        return true;
    }

    static bool save(const std::string& path, const AppConfig& cfg) {
        std::ofstream ofs(path, std::ios::trunc);
        if (!ofs) return false;
        ofs << "proxy_port=" << cfg.proxy_port << "\n"
            << "dns_mode=" << cfg.dns_mode << "\n"
            << "dns_port=" << cfg.dns_port << "\n"
            << "sni_port=" << cfg.sni_port << "\n"
            << "upstream_dns=" << cfg.upstream_dns << "\n"
            << "language=" << cfg.language << "\n"
            << "region_pref=" << cfg.region_pref << "\n"
            << "auto_discover_on_start=" << (cfg.auto_discover_on_start ? 1 : 0) << "\n"
            << "verbose=" << (cfg.verbose ? 1 : 0) << "\n";
        return true;
    }

    static int run_hidden_cmd(const std::string& cmd) {
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::string full = "cmd.exe /c " + cmd;
        if (!CreateProcessA(nullptr, full.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            return -1;
        }
        WaitForSingleObject(pi.hProcess, 8000);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return static_cast<int>(code);
    }

    // Adds Windows Firewall inbound allow rules for Switch LAN traffic (requires Admin)
    static bool allow_firewall_ports(uint16_t proxy_port, bool include_dns_sni) {
        if (!is_admin()) return false;
        run_hidden_cmd("netsh advfirewall firewall delete rule name=\"SwitchSmartProxy-HTTP\" >nul 2>&1");
        int r1 = run_hidden_cmd("netsh advfirewall firewall add rule name=\"SwitchSmartProxy-HTTP\" "
                                "dir=in action=allow protocol=TCP localport=" + std::to_string(proxy_port));
        if (include_dns_sni) {
            run_hidden_cmd("netsh advfirewall firewall delete rule name=\"SwitchSmartProxy-DNS\" >nul 2>&1");
            run_hidden_cmd("netsh advfirewall firewall add rule name=\"SwitchSmartProxy-DNS\" "
                           "dir=in action=allow protocol=UDP localport=53");
            run_hidden_cmd("netsh advfirewall firewall delete rule name=\"SwitchSmartProxy-SNI\" >nul 2>&1");
            run_hidden_cmd("netsh advfirewall firewall add rule name=\"SwitchSmartProxy-SNI\" "
                           "dir=in action=allow protocol=TCP localport=443");
        }
        return r1 == 0;
    }
};

} // namespace ssp
