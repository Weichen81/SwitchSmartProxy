#include "config.hpp"
#include "domains.hpp"
#include "http_connect_proxy.hpp"
#include "i18n.hpp"
#include "logger.hpp"
#include "node_discovery.hpp"
#include "sni_proxy.hpp"
#include "tray_ui.hpp"

#include <shellapi.h>
#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Single-instance guard
    HANDLE h_mutex = CreateMutexW(nullptr, TRUE, L"Global\\SwitchSmartProxy_SingleInstance_v01");
    if (h_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"SwitchSmartProxyMainWnd", nullptr);
        if (existing) {
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        }
        CloseHandle(h_mutex);
        return 0;
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (h_mutex) CloseHandle(h_mutex);
        return 1;
    }

    using namespace ssp;

    AppConfig cfg;
    const std::string cfg_path = AppConfigManager::default_config_path();
    const std::string dom_path = AppConfigManager::default_domains_path();
    const std::string nodes_path = AppConfigManager::default_nodes_path();
    AppConfigManager::load(cfg_path, cfg);

    I18n::apply_config_pref(cfg.language);

    Logger::instance().enable_file_logging(AppConfigManager::exe_dir() + "\\SwitchSmartProxy.log");

    std::string lan_ip = AppConfigManager::detect_lan_ip();

    DomainRouter router;
    router.ensure_config_file(dom_path);

    NodePool pool;
    pool.load_seeds_and_file(nodes_path);
    pool.set_region_pref(cfg.region_pref);

    ProxyStats stats;
    std::string effective_upstream = cfg.upstream_dns;
    if (AppConfigManager::detect_original_dns(lan_ip, effective_upstream)) {
        log_info(std::string(TRS("[DNS] 自动继承本机网卡上游 DNS: ", "[DNS] Inherited host NIC upstream DNS: ")) +
                 effective_upstream +
                 TRS("（不修改本机 DNS 设置）", " (host NIC DNS left untouched)"));
    } else {
        log_info(std::string(TRS("[DNS] 使用默认上游 DNS: ", "[DNS] Using fallback upstream DNS: ")) + effective_upstream);
    }

    HttpConnectProxy http_proxy(cfg.proxy_port, router, pool, stats);
    auto dns_sni = std::make_unique<SwitchDnsSniServer>(
        lan_ip, cfg.dns_port, cfg.sni_port, effective_upstream, router, pool, stats);

    std::atomic<bool> busy_discover{false};

    TrayUI::Callbacks cbs;
    cbs.on_discover = [&]() {
        if (busy_discover.exchange(true)) return;
        std::thread([&]() {
            NodeDiscoverer::discover_and_benchmark(pool, nodes_path);
            busy_discover = false;
        }).detach();
    };
    cbs.on_benchmark = [&]() {
        if (busy_discover.exchange(true)) return;
        std::thread([&]() {
            NodeDiscoverer::benchmark_pool(pool, nodes_path);
            busy_discover = false;
        }).detach();
    };
    cbs.on_set_dns_mode = [&](int mode) -> bool {
        DnsMode dm = static_cast<DnsMode>(mode);
        if (dm == DnsMode::Off) {
            dns_sni->stop();
            cfg.dns_mode = 0;
            AppConfigManager::save(cfg_path, cfg);
            log_info(TRS("[Mode] 已切换为：仅 HTTP 代理 :8080 模式。", "[Mode] Switched to: Proxy :8080 Only."));
            return true;
        }
        if (!dns_sni->start(dm)) {
            log_error(TRS("[Mode] 启动失败！端口 53 或 443 被占用（如 XboxSmartProxy）或需要管理员权限。",
                          "[Mode] Failed to bind port 53 or 443 (port busy or Admin required)."));
            return false;
        }
        cfg.dns_mode = mode;
        AppConfigManager::save(cfg_path, cfg);
        if (dm == DnsMode::DirectDns) {
            log_info(std::string(TRS("[SmartDNS-Direct] 已启用纯 DNS 直连！Switch 设主 DNS 为 ",
                                     "[SmartDNS-Direct] Enabled! Set Switch Primary DNS to ")) + lan_ip +
                     TRS("，游戏下载直连最快 Akamai 节点（流量不经过本机）。",
                         " (downloads go directly to fastest Akamai edge, zero PC relay)."));
        } else {
            log_info(std::string(TRS("[DNS+SNI] 已启用 DNS:53 + SNI:443 中转！Switch 设主 DNS 为 ",
                                     "[DNS+SNI] Enabled! Set Switch Primary DNS to ")) + lan_ip);
        }
        return true;
    };
    cbs.on_allow_firewall = [&]() {
        if (AppConfigManager::is_admin()) {
            if (AppConfigManager::allow_firewall_ports(cfg.proxy_port, true)) {
                log_info(TRS("[Firewall] 已成功添加 Windows 防火墙放行规则 (TCP 8080 / UDP 53 / TCP 443)！",
                             "[Firewall] Windows Firewall inbound rules added (TCP 8080 / UDP 53 / TCP 443)."));
            } else {
                log_error(TRS("[Firewall] 添加防火墙规则失败。", "[Firewall] Failed to add firewall rules."));
            }
        } else {
            std::wstring cmd = L"/c netsh advfirewall firewall add rule name=\"SwitchSmartProxy-HTTP\" "
                               L"dir=in action=allow protocol=TCP localport=" + std::to_wstring(cfg.proxy_port) +
                               L" & netsh advfirewall firewall add rule name=\"SwitchSmartProxy-DNS\" "
                               L"dir=in action=allow protocol=UDP localport=53"
                               L" & netsh advfirewall firewall add rule name=\"SwitchSmartProxy-SNI\" "
                               L"dir=in action=allow protocol=TCP localport=443";
            HINSTANCE res = ShellExecuteW(nullptr, L"runas", L"cmd.exe", cmd.c_str(), nullptr, SW_HIDE);
            if (reinterpret_cast<INT_PTR>(res) > 32) {
                log_info(TRS("[Firewall] 已请求管理员权限放行防火墙端口 (8080/53/443)。",
                             "[Firewall] Requested UAC elevation to allow ports 8080/53/443."));
            } else {
                log_warn(TRS("[Firewall] 用户取消了防火墙提权。", "[Firewall] UAC firewall elevation cancelled."));
            }
        }
    };
    cbs.on_save_config = [&]() { AppConfigManager::save(cfg_path, cfg); };
    cbs.on_exit = [&]() {
        dns_sni->stop();
        http_proxy.stop();
        AppConfigManager::save(cfg_path, cfg);
    };

    TrayUI ui(cfg, lan_ip, pool, stats, std::move(cbs));
    Logger::instance().set_sink([&ui](const std::string& line) { ui.post_log(line); });
    pool.set_on_update([&ui]() { ui.post_nodes_updated(); });

    log_info("============================================================");
    log_info("SwitchSmartProxy v0.1 — Nintendo Switch 1 & 2 CDN Accelerator");
    log_info(std::string(TRS("本机局域网 IP: ", "Detected LAN IP: ")) + lan_ip);

    if (http_proxy.start_async()) {
        log_info(std::string(TRS("[Proxy] HTTP/HTTPS 代理已启动，监听 ", "[Proxy] HTTP/HTTPS proxy listening on ")) +
                 lan_ip + ":" + std::to_string(cfg.proxy_port));
    } else {
        log_error(std::string(TRS("[Proxy] 无法监听端口 ", "[Proxy] Failed to bind port ")) + std::to_string(cfg.proxy_port));
    }

    if (cfg.dns_mode == 1 || cfg.dns_mode == 2) {
        DnsMode dm = static_cast<DnsMode>(cfg.dns_mode);
        if (dns_sni->start(dm)) {
            log_info(std::string(dm == DnsMode::DirectDns
                ? TRS("[SmartDNS-Direct] 已自动启动纯 DNS 直连，主 DNS: ", "[SmartDNS-Direct] Started Direct SmartDNS, Primary DNS: ")
                : TRS("[DNS+SNI] 已自动启动 DNS:53 + SNI:443，主 DNS: ", "[DNS+SNI] Started DNS:53 + SNI:443, Primary DNS: ")) + lan_ip);
        } else {
            log_warn(TRS("[Mode] 自动启动 DNS 模式失败（端口被占用或需管理员权限），已回退到仅 HTTP 代理模式。",
                         "[Mode] Auto-start DNS mode failed (port busy or Admin needed), using Proxy :8080 mode."));
            cfg.dns_mode = 0;
        }
    }

    if (AppConfigManager::is_admin()) {
        std::thread([port = cfg.proxy_port]() {
            if (AppConfigManager::allow_firewall_ports(port, true)) {
                log_info(TRS("[Firewall] 已自动放行 Windows 防火墙端口 (TCP 8080 / UDP 53 / TCP 443)。",
                             "[Firewall] Automatically configured Windows Firewall rules (TCP 8080 / UDP 53 / TCP 443)."));
            }
        }).detach();
    }

    if (cfg.auto_discover_on_start) {
        std::thread([&]() {
            if (!busy_discover.exchange(true)) {
                NodeDiscoverer::discover_and_benchmark(pool, nodes_path);
                busy_discover = false;
            }
        }).detach();
    }

    int rc = ui.run();

    WSACleanup();
    if (h_mutex) CloseHandle(h_mutex);
    return rc;
}
