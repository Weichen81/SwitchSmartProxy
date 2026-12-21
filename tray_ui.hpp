#pragma once

#include "config.hpp"
#include "domains.hpp"
#include "http_connect_proxy.hpp"
#include "i18n.hpp"
#include "logger.hpp"
#include "node_discovery.hpp"
#include "sni_proxy.hpp"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <functional>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace ssp {

class TrayUI {
public:
    struct Callbacks {
        std::function<void()> on_discover;
        std::function<void()> on_benchmark;
        std::function<bool(int)> on_set_dns_mode;
        std::function<void()> on_allow_firewall;
        std::function<void()> on_save_config;
        std::function<void()> on_exit;
    };

    TrayUI(AppConfig& cfg, std::string lan_ip, NodePool& pool, ProxyStats& stats, Callbacks cbs)
        : cfg_(cfg), lan_ip_(std::move(lan_ip)), pool_(pool), stats_(stats), cbs_(std::move(cbs)) {
        speed_history_.assign(60, 0.0);
    }

    ~TrayUI() {
        if (hwnd_) DestroyWindow(hwnd_);
        if (font_ui_) DeleteObject(font_ui_);
        if (font_bold_) DeleteObject(font_bold_);
        if (font_title_) DeleteObject(font_title_);
        if (font_big_) DeleteObject(font_big_);
        if (font_mono_) DeleteObject(font_mono_);
        if (br_bg_) DeleteObject(br_bg_);
        if (br_card_) DeleteObject(br_card_);
        if (br_edit_) DeleteObject(br_edit_);
    }

    int run() {
        HINSTANCE hInst = GetModuleHandleW(nullptr);
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&icc);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wnd_proc_static;
        wc.hInstance = hInst;
        wc.lpszClassName = L"SwitchSmartProxyMainWnd";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
        wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
        wc.hbrBackground = nullptr;
        RegisterClassExW(&wc);

        HDC sc_dc = GetDC(nullptr);
        dpi_ = sc_dc ? GetDeviceCaps(sc_dc, LOGPIXELSX) : 96;
        if (sc_dc) ReleaseDC(nullptr, sc_dc);
        if (dpi_ < 96) dpi_ = 96;

        int w = S(1060), h = S(780);
        int sx = std::max(0, (GetSystemMetrics(SM_CXSCREEN) - w) / 2);
        int sy = std::max(0, (GetSystemMetrics(SM_CYSCREEN) - h) / 2);

        hwnd_ = CreateWindowExW(
            0, wc.lpszClassName, L"SwitchSmartProxy v0.1",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            sx, sy, w, h, nullptr, nullptr, hInst, this);
        if (!hwnd_) return 1;

        BOOL dark = FALSE;
        DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }

    void post_log(const std::string& line) {
        {
            std::lock_guard<std::mutex> lk(log_mu_);
            pending_logs_.push_back(line);
            if (pending_logs_.size() > 500) pending_logs_.pop_front();
        }
        if (hwnd_) PostMessageW(hwnd_, WM_APP_LOG, 0, 0);
    }

    void post_nodes_updated() {
        if (hwnd_) PostMessageW(hwnd_, WM_APP_NODES, 0, 0);
    }

private:
    static constexpr UINT WM_APP_LOG   = WM_APP + 1;
    static constexpr UINT WM_APP_NODES = WM_APP + 2;
    static constexpr UINT WM_APP_TRAY  = WM_APP + 3;
    static constexpr UINT_PTR TIMER_STATS = 1001;

    enum ControlId {
        ID_BTN_DISCOVER = 101,
        ID_BTN_BENCH,
        ID_BTN_COPY_IP,
        ID_BTN_FIREWALL,
        ID_BTN_LANG,
        ID_CHK_PIN,
        ID_BTN_CLEAR_LOG,
        ID_COMBO_REGION,
        ID_COMBO_DNS_MODE,
        ID_CHK_AUTOSCROLL,
        ID_LIST_NODES,
        ID_EDIT_LOG,
        ID_TRAY_SHOW = 301,
        ID_TRAY_DISCOVER,
        ID_TRAY_EXIT
    };

    // High-Contrast Nintendo Switch Light Fluent Palette (ultra-clear readability)
    static constexpr COLORREF COL_BG      = RGB(243, 245, 249); // Soft cool light canvas
    static constexpr COLORREF COL_CARD    = RGB(255, 255, 255); // Crisp white card
    static constexpr COLORREF COL_BORDER  = RGB(212, 219, 230); // Subtle crisp border
    static constexpr COLORREF COL_TEXT    = RGB(17, 24, 39);    // Deep slate ink (max contrast)
    static constexpr COLORREF COL_MUTED   = RGB(75, 85, 99);    // Clear secondary gray
    static constexpr COLORREF COL_BLUE    = RGB(0, 120, 212);   // Crisp Switch/Fluent Blue
    static constexpr COLORREF COL_RED     = RGB(230, 0, 18);    // Joy-Con Neon Red
    static constexpr COLORREF COL_GREEN   = RGB(22, 163, 74);
    static constexpr COLORREF COL_EDIT_BG = RGB(250, 251, 253); // Clean light table/log bg

    AppConfig& cfg_;
    std::string lan_ip_;
    NodePool& pool_;
    ProxyStats& stats_;
    Callbacks cbs_;

    HWND hwnd_ = nullptr;
    HWND btn_discover_ = nullptr;
    HWND btn_bench_ = nullptr;
    HWND btn_copy_ip_ = nullptr;
    HWND btn_firewall_ = nullptr;
    HWND btn_lang_ = nullptr;
    HWND chk_pin_ = nullptr;
    HWND btn_clear_log_ = nullptr;
    HWND combo_region_ = nullptr;
    HWND combo_dns_mode_ = nullptr;
    HWND chk_autoscroll_ = nullptr;
    HWND list_nodes_ = nullptr;
    HWND edit_log_ = nullptr;

    HFONT font_ui_ = nullptr;
    HFONT font_bold_ = nullptr;
    HFONT font_title_ = nullptr;
    HFONT font_big_ = nullptr;
    HFONT font_mono_ = nullptr;
    HBRUSH br_bg_ = nullptr;
    HBRUSH br_card_ = nullptr;
    HBRUSH br_edit_ = nullptr;
    int dpi_ = 96;

    int S(int px) const { return MulDiv(px, dpi_, 96); }

    NOTIFYICONDATAW nid_{};
    bool tray_added_ = false;
    bool autoscroll_ = true;
    bool pin_checked_ = false;

    std::mutex log_mu_;
    std::deque<std::string> pending_logs_;

    uint64_t last_bytes_ = 0;
    double cur_speed_mbps_ = 0.0;
    std::deque<double> speed_history_;

    static std::wstring utf8_to_wide(const std::string& s) {
        if (s.empty()) return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(len, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
        return w;
    }

    static std::string wide_to_utf8(const std::wstring& w) {
        if (w.empty()) return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(len, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr);
        return s;
    }

    static LRESULT CALLBACK wnd_proc_static(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        TrayUI* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = reinterpret_cast<TrayUI*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        } else {
            self = reinterpret_cast<TrayUI*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->wnd_proc(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    void create_controls() {
        HDC w_dc = GetDC(hwnd_);
        int w_dpi = w_dc ? GetDeviceCaps(w_dc, LOGPIXELSX) : 96;
        if (w_dc) ReleaseDC(hwnd_, w_dc);
        if (w_dpi >= 96) dpi_ = w_dpi;

        const wchar_t* ui_face = L"Microsoft YaHei UI";
        font_ui_    = CreateFontW(-S(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, ui_face);
        font_bold_  = CreateFontW(-S(16), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, ui_face);
        font_title_ = CreateFontW(-S(25), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, ui_face);
        font_big_   = CreateFontW(-S(23), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, ui_face);
        font_mono_  = CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Consolas");

        br_bg_   = CreateSolidBrush(COL_BG);
        br_card_ = CreateSolidBrush(COL_CARD);
        br_edit_ = CreateSolidBrush(COL_EDIT_BG);

        auto mk_btn = [&](int id, const wchar_t* text) {
            HWND b = CreateWindowExW(0, L"BUTTON", text,
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, S(100), S(36),
                hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
            SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(font_bold_), TRUE);
            return b;
        };

        btn_discover_  = mk_btn(ID_BTN_DISCOVER, L"Discover");
        btn_bench_     = mk_btn(ID_BTN_BENCH, L"Benchmark");
        btn_copy_ip_   = mk_btn(ID_BTN_COPY_IP, L"Copy");
        btn_firewall_  = mk_btn(ID_BTN_FIREWALL, L"Firewall");
        btn_lang_      = mk_btn(ID_BTN_LANG, L"EN / 中文");
        btn_clear_log_ = mk_btn(ID_BTN_CLEAR_LOG, L"Clear");

        chk_pin_ = CreateWindowExW(0, L"BUTTON", L"Pin Node",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, S(120), S(26),
            hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_CHK_PIN)), nullptr, nullptr);
        SendMessageW(chk_pin_, WM_SETFONT, reinterpret_cast<WPARAM>(font_ui_), TRUE);

        combo_region_ = CreateWindowExW(0, L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
            0, 0, S(160), S(240), hwnd_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_COMBO_REGION)), nullptr, nullptr);
        SendMessageW(combo_region_, WM_SETFONT, reinterpret_cast<WPARAM>(font_ui_), TRUE);
        SendMessageW(combo_region_, CB_SETITEMHEIGHT, 0, S(28));

        combo_dns_mode_ = CreateWindowExW(0, L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
            0, 0, S(220), S(180), hwnd_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_COMBO_DNS_MODE)), nullptr, nullptr);
        SendMessageW(combo_dns_mode_, WM_SETFONT, reinterpret_cast<WPARAM>(font_ui_), TRUE);
        SendMessageW(combo_dns_mode_, CB_SETITEMHEIGHT, 0, S(28));

        chk_autoscroll_ = CreateWindowExW(0, L"BUTTON", L"Auto-scroll",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, S(140), S(26),
            hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_CHK_AUTOSCROLL)), nullptr, nullptr);
        SendMessageW(chk_autoscroll_, WM_SETFONT, reinterpret_cast<WPARAM>(font_ui_), TRUE);

        list_nodes_ = CreateWindowExW(0, WC_LISTVIEWW, L"",
            WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_BORDER,
            0, 0, 100, 100, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_LIST_NODES)), nullptr, nullptr);
        ListView_SetExtendedListViewStyle(list_nodes_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);
        SendMessageW(list_nodes_, WM_SETFONT, reinterpret_cast<WPARAM>(font_ui_), TRUE);
        SetWindowTheme(list_nodes_, L"Explorer", nullptr);
        ListView_SetBkColor(list_nodes_, COL_CARD);
        ListView_SetTextBkColor(list_nodes_, COL_CARD);
        ListView_SetTextColor(list_nodes_, COL_TEXT);

        const int widths[] = {S(50), S(185), S(235), S(125), S(155), S(130)};
        for (int i = 0; i < 6; ++i) {
            LVCOLUMNW col{};
            col.mask = LVCF_WIDTH | LVCF_TEXT | LVCF_FMT;
            col.fmt = (i == 0) ? LVCFMT_RIGHT : LVCFMT_LEFT;
            col.cx = widths[i];
            col.pszText = const_cast<wchar_t*>(L"");
            SendMessageW(list_nodes_, LVM_INSERTCOLUMNW, i, reinterpret_cast<LPARAM>(&col));
        }

        edit_log_ = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_BORDER,
            0, 0, 100, 100, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_EDIT_LOG)), nullptr, nullptr);
        SendMessageW(edit_log_, WM_SETFONT, reinterpret_cast<WPARAM>(font_mono_), TRUE);
        SendMessageW(edit_log_, EM_SETLIMITTEXT, 262144, 0);

        add_tray_icon();
        apply_language();
        refresh_nodes_list();
        SetTimer(hwnd_, TIMER_STATS, 1000, nullptr);
    }

    void add_tray_icon() {
        nid_.cbSize = sizeof(nid_);
        nid_.hWnd = hwnd_;
        nid_.uID = 1;
        nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid_.uCallbackMessage = WM_APP_TRAY;
        nid_.hIcon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
        wcsncpy_s(nid_.szTip, L"SwitchSmartProxy v0.1", _TRUNCATE);
        tray_added_ = (Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE);
    }

    void remove_tray_icon() {
        if (tray_added_) {
            Shell_NotifyIconW(NIM_DELETE, &nid_);
            tray_added_ = false;
        }
    }

    void apply_language() {
        SetWindowTextW(btn_discover_,  TRW(L"采集节点", L"Discover"));
        SetWindowTextW(btn_bench_,     TRW(L"测速", L"Test"));
        SetWindowTextW(btn_copy_ip_,   TRW(L"复制代理地址", L"Copy Proxy"));
        SetWindowTextW(btn_firewall_,  TRW(L"最小化到托盘", L"Hide to Tray"));
        SetWindowTextW(btn_lang_,      I18n::is_en() ? L"中文" : L"EN");
        SetWindowTextW(chk_pin_,       TRW(L"锁定", L"Lock"));
        SetWindowTextW(btn_clear_log_, TRW(L"清空日志", L"Clear Log"));
        SetWindowTextW(chk_autoscroll_, TRW(L"自动滚动", L"Auto-scroll"));

        if (combo_dns_mode_) {
            const wchar_t* modes[] = {
                TRW(L"模式: 仅代理 :8080", L"Mode: Proxy :8080"),
                TRW(L"模式: 纯 DNS 直连 (不走本机)", L"Mode: Smart DNS (Direct)"),
                TRW(L"模式: DNS:53 + SNI:443 中转", L"Mode: DNS + SNI Relay")
            };
            SendMessageW(combo_dns_mode_, CB_RESETCONTENT, 0, 0);
            for (int i = 0; i < 3; ++i) {
                SendMessageW(combo_dns_mode_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(modes[i]));
            }
            int cur = std::clamp(cfg_.dns_mode, 0, 2);
            SendMessageW(combo_dns_mode_, CB_SETCURSEL, cur, 0);
        }

        if (combo_region_) {
            const char* codes[] = {"AUTO", "HK", "JP", "KR", "TW", "SG", "US"};
            const wchar_t* labels[] = {
                TRW(L"地区: 自动择优", L"Region: Auto"),
                TRW(L"优先: 香港 (HK)", L"Prefer: Hong Kong"),
                TRW(L"优先: 日本 (JP)", L"Prefer: Japan"),
                TRW(L"优先: 韩国 (KR)", L"Prefer: Korea"),
                TRW(L"优先: 台湾 (TW)", L"Prefer: Taiwan"),
                TRW(L"优先: 新加坡 (SG)", L"Prefer: Singapore"),
                TRW(L"优先: 美国 (US)", L"Prefer: US West")
            };
            SendMessageW(combo_region_, CB_RESETCONTENT, 0, 0);
            int sel = 0;
            for (int i = 0; i < 7; ++i) {
                SendMessageW(combo_region_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(labels[i]));
                if (cfg_.region_pref == codes[i]) sel = i;
            }
            SendMessageW(combo_region_, CB_SETCURSEL, sel, 0);
        }

        const wchar_t* headers[6] = {
            L"#",
            L"CDN IP",
            TRW(L"地区 / 节点", L"Region"),
            TRW(L"TLS 延迟", L"TLS Latency"),
            TRW(L"状态", L"Status"),
            TRW(L"来源", L"Source")
        };
        for (int i = 0; i < 6; ++i) {
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT;
            col.pszText = const_cast<wchar_t*>(headers[i]);
            SendMessageW(list_nodes_, LVM_SETCOLUMNW, i, reinterpret_cast<LPARAM>(&col));
        }
        InvalidateRect(hwnd_, nullptr, TRUE);
    }

    void layout_controls(int w, int h) {
        const int pad = S(18);
        // Top header right buttons
        MoveWindow(btn_lang_,     w - pad - S(66),  S(16), S(66),  S(32), TRUE);
        MoveWindow(btn_firewall_, w - pad - S(204), S(16), S(128), S(32), TRUE);

        // Copy proxy button inside setup banner
        MoveWindow(btn_copy_ip_,  w - pad - S(148), S(78), S(132), S(36), TRUE);

        // Action bar below speed chart card: Discover | Test | Mode | Region | [x] Lock
        int ay = S(286);
        int btn_h = S(36);
        MoveWindow(btn_discover_,   pad,          ay, S(104), btn_h, TRUE);
        MoveWindow(btn_bench_,      pad + S(112), ay, S(84),  btn_h, TRUE);
        int item_h = static_cast<int>(SendMessageW(combo_dns_mode_, CB_GETITEMHEIGHT, static_cast<WPARAM>(-1), 0));
        int combo_h = (item_h > 0) ? (item_h + 6) : S(26);
        int cy_cb = ay + std::max(0, (btn_h - combo_h) / 2);
        MoveWindow(combo_dns_mode_, pad + S(208), cy_cb, S(238), S(180), TRUE);
        MoveWindow(combo_region_,   pad + S(454), cy_cb, S(162), S(240), TRUE);
        MoveWindow(chk_pin_,        pad + S(628), ay + (btn_h - S(26)) / 2, S(96), S(26), TRUE);

        // Node leaderboard ListView + Log Edit split
        int top_lists = ay + S(48);
        int avail_h = std::max(S(220), h - top_lists - pad);
        int nodes_h = std::max(S(150), avail_h * 52 / 100);
        int log_top = top_lists + nodes_h + S(40);
        int log_h   = std::max(S(100), h - log_top - pad);

        MoveWindow(list_nodes_, pad, top_lists, w - pad * 2, nodes_h, TRUE);
        MoveWindow(chk_autoscroll_, w - pad - S(240), top_lists + nodes_h + S(8), S(120), S(26), TRUE);
        MoveWindow(btn_clear_log_,  w - pad - S(108), top_lists + nodes_h + S(5), S(108), S(30), TRUE);
        MoveWindow(edit_log_,   pad, log_top,   w - pad * 2, log_h, TRUE);
    }

    void refresh_nodes_list() {
        if (!list_nodes_) return;
        auto nodes = pool_.snapshot();
        SendMessageW(list_nodes_, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(list_nodes_);

        for (size_t i = 0; i < nodes.size(); ++i) {
            const auto& n = nodes[i];
            std::wstring idx_s = std::to_wstring(i + 1);
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = static_cast<int>(i);
            item.pszText = const_cast<wchar_t*>(idx_s.c_str());
            SendMessageW(list_nodes_, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item));

            auto set_sub = [&](int col, const std::wstring& txt) {
                LVITEMW sub{};
                sub.iSubItem = col;
                sub.pszText = const_cast<wchar_t*>(txt.c_str());
                SendMessageW(list_nodes_, LVM_SETITEMTEXTW, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&sub));
            };

            set_sub(1, utf8_to_wide(n.ip));
            set_sub(2, utf8_to_wide(n.region));
            if (!n.tested) {
                set_sub(3, L"-");
                set_sub(4, TRW(L"待测速", L"Untested"));
            } else if (n.tls_ok) {
                set_sub(3, std::to_wstring(n.latency_ms) + L" ms");
                set_sub(4, n.pinned ? TRW(L"★ 已锁定", L"★ Pinned") : TRW(L"● TLS 正常", L"● TLS OK"));
            } else {
                set_sub(3, L"Timeout");
                set_sub(4, TRW(L"✕ 不可达", L"✕ Unreachable"));
            }
            set_sub(5, utf8_to_wide(n.source));
        }

        bool any_pinned = false;
        for (const auto& n : nodes) if (n.pinned) { any_pinned = true; break; }
        if (pin_checked_ != any_pinned) {
            pin_checked_ = any_pinned;
            if (chk_pin_) InvalidateRect(chk_pin_, nullptr, TRUE);
        }

        SendMessageW(list_nodes_, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list_nodes_, nullptr, TRUE);
    }

    void flush_logs() {
        std::deque<std::string> batch;
        {
            std::lock_guard<std::mutex> lk(log_mu_);
            batch.swap(pending_logs_);
        }
        if (batch.empty() || !edit_log_) return;

        std::string combined;
        for (const auto& s : batch) {
            combined += s;
            combined += "\r\n";
        }
        std::wstring w = utf8_to_wide(combined);

        int len = GetWindowTextLengthW(edit_log_);
        if (len > 180000) {
            SendMessageW(edit_log_, EM_SETSEL, 0, 90000);
            SendMessageW(edit_log_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(L""));
            len = GetWindowTextLengthW(edit_log_);
        }
        SendMessageW(edit_log_, EM_SETSEL, len, len);
        SendMessageW(edit_log_, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(w.c_str()));
        if (autoscroll_) {
            SendMessageW(edit_log_, WM_VSCROLL, SB_BOTTOM, 0);
        }
    }

    std::string selected_node_ip() {
        int sel = ListView_GetNextItem(list_nodes_, -1, LVNI_SELECTED);
        if (sel < 0) return {};
        wchar_t buf[64]{};
        LVITEMW lvi{};
        lvi.iSubItem = 1;
        lvi.pszText = buf;
        lvi.cchTextMax = 64;
        SendMessageW(list_nodes_, LVM_GETITEMTEXTW, static_cast<WPARAM>(sel), reinterpret_cast<LPARAM>(&lvi));
        return wide_to_utf8(buf);
    }

    static std::wstring format_bytes(uint64_t b) {
        std::wostringstream oss;
        oss << std::fixed << std::setprecision(2);
        if (b >= (1ULL << 30)) oss << (static_cast<double>(b) / (1ULL << 30)) << L" GB";
        else if (b >= (1ULL << 20)) oss << (static_cast<double>(b) / (1ULL << 20)) << L" MB";
        else if (b >= 1024) oss << (static_cast<double>(b) / 1024.0) << L" KB";
        else oss << b << L" B";
        return oss.str();
    }

    void draw_owner_button(const DRAWITEMSTRUCT* dis) {
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;

        // Custom high-contrast checkbox for Auto-scroll & Pin Node
        if (dis->CtlID == ID_CHK_AUTOSCROLL || dis->CtlID == ID_CHK_PIN) {
            FillRect(hdc, &rc, br_bg_);
            bool checked = (dis->CtlID == ID_CHK_AUTOSCROLL) ? autoscroll_ : pin_checked_;
            int box = S(18);
            int bx = rc.left + S(2);
            int by = rc.top + ((rc.bottom - rc.top) - box) / 2;
            HBRUSH bfill = CreateSolidBrush(checked ? COL_BLUE : COL_CARD);
            HPEN bpen = CreatePen(PS_SOLID, 1, checked ? COL_BLUE : COL_MUTED);
            HGDIOBJ ob = SelectObject(hdc, bfill);
            HGDIOBJ op = SelectObject(hdc, bpen);
            RoundRect(hdc, bx, by, bx + box, by + box, S(4), S(4));
            SelectObject(hdc, ob);
            SelectObject(hdc, op);
            DeleteObject(bfill);
            DeleteObject(bpen);

            if (checked) {
                HPEN cpen = CreatePen(PS_SOLID, std::max(2, S(2)), RGB(255, 255, 255));
                HGDIOBJ oc = SelectObject(hdc, cpen);
                MoveToEx(hdc, bx + S(4), by + S(9), nullptr);
                LineTo(hdc, bx + S(8), by + S(13));
                LineTo(hdc, bx + S(14), by + S(5));
                SelectObject(hdc, oc);
                DeleteObject(cpen);
            }

            wchar_t text[128]{};
            GetWindowTextW(dis->hwndItem, text, 128);
            RECT trc{bx + box + S(8), rc.top, rc.right, rc.bottom};
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, COL_TEXT);
            SelectObject(hdc, font_ui_);
            DrawTextW(hdc, text, -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            return;
        }

        bool pressed = (dis->itemState & ODS_SELECTED) != 0;
        bool primary = (dis->CtlID == ID_BTN_DISCOVER || dis->CtlID == ID_BTN_COPY_IP);

        COLORREF bg = primary ? (pressed ? RGB(0, 95, 175) : COL_BLUE)
                              : (pressed ? RGB(226, 232, 240) : COL_CARD);
        COLORREF fg = primary ? RGB(255, 255, 255) : COL_TEXT;

        HBRUSH br = CreateSolidBrush(bg);
        HPEN pen = CreatePen(PS_SOLID, 1, primary ? COL_BLUE : COL_BORDER);
        HGDIOBJ old_b = SelectObject(hdc, br);
        HGDIOBJ old_p = SelectObject(hdc, pen);
        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 8, 8);
        SelectObject(hdc, old_b);
        SelectObject(hdc, old_p);
        DeleteObject(br);
        DeleteObject(pen);

        wchar_t text[128]{};
        GetWindowTextW(dis->hwndItem, text, 128);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, fg);
        SelectObject(hdc, font_bold_);
        DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    void paint_main(HDC hdc, const RECT& rc) {
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
        HGDIOBJ old_bmp = SelectObject(mem, bmp);

        FillRect(mem, &rc, br_bg_);
        SetBkMode(mem, TRANSPARENT);

        const int pad = S(18);

        // Top Switch Joy-Con accent bar (Neon Blue + Neon Red)
        RECT bar_l{0, 0, w / 2, S(4)};
        RECT bar_r{w / 2, 0, w, S(4)};
        HBRUSH br_blue = CreateSolidBrush(COL_BLUE);
        HBRUSH br_red  = CreateSolidBrush(COL_RED);
        FillRect(mem, &bar_l, br_blue);
        FillRect(mem, &bar_r, br_red);
        DeleteObject(br_blue);
        DeleteObject(br_red);

        // Title & Subtitle
        SelectObject(mem, font_title_);
        SetTextColor(mem, COL_TEXT);
        TextOutW(mem, pad, S(14), L"SwitchSmartProxy v0.1", 21);

        SelectObject(mem, font_ui_);
        SetTextColor(mem, COL_MUTED);
        const wchar_t* sub = TRW(L"任天堂 Switch 1 & 2  Akamai CDN 加速代理",
                                 L"Nintendo Switch 1 & 2 Akamai CDN Accelerator");
        TextOutW(mem, pad + S(322), S(23), sub, static_cast<int>(wcslen(sub)));

        // Helper to draw dark card
        auto draw_card = [&](int x, int y, int cw, int ch) {
            HBRUSH cb = CreateSolidBrush(COL_CARD);
            HPEN cp = CreatePen(PS_SOLID, 1, COL_BORDER);
            HGDIOBJ ob = SelectObject(mem, cb);
            HGDIOBJ op = SelectObject(mem, cp);
            RoundRect(mem, x, y, x + cw, y + ch, S(10), S(10));
            SelectObject(mem, ob);
            SelectObject(mem, op);
            DeleteObject(cb);
            DeleteObject(cp);
        };

        // Setup Banner Card (y = 64..130)
        draw_card(pad, S(64), w - pad * 2, S(66));
        SelectObject(mem, font_bold_);
        SetTextColor(mem, COL_BLUE);
        const wchar_t* setup_lbl = TRW(L"Switch 代理设置：", L"Switch Proxy:");
        TextOutW(mem, pad + S(16), S(76), setup_lbl, static_cast<int>(wcslen(setup_lbl)));

        std::wstring proxy_str = utf8_to_wide(lan_ip_) + L"  :  " + std::to_wstring(cfg_.proxy_port);
        SelectObject(mem, font_big_);
        SetTextColor(mem, COL_TEXT);
        TextOutW(mem, pad + S(165), S(70), proxy_str.c_str(), static_cast<int>(proxy_str.size()));

        SelectObject(mem, font_ui_);
        SetTextColor(mem, COL_MUTED);
        const wchar_t* guide = TRW(L"Switch 互联网设置 → 代理服务器 → 启用 → 填入上方 IP 和端口 8080（无需修改电脑 DNS）",
                                   L"On Switch: Internet Settings -> Proxy Settings -> ON -> Enter Server IP & Port 8080");
        TextOutW(mem, pad + S(16), S(103), guide, static_cast<int>(wcslen(guide)));

        // Dashboard Stats + Speed Chart Card (y = 142..274)
        draw_card(pad, S(142), w - pad * 2, S(132));

        // Left side stats
        std::wostringstream sp_ss;
        sp_ss << std::fixed << std::setprecision(2) << cur_speed_mbps_ << L" MB/s";
        std::wstring sp_str = sp_ss.str();

        SelectObject(mem, font_ui_);
        SetTextColor(mem, COL_MUTED);
        const wchar_t* lbl_sp = TRW(L"实时速度", L"Live Speed");
        TextOutW(mem, pad + S(18), S(152), lbl_sp, static_cast<int>(wcslen(lbl_sp)));

        SelectObject(mem, font_big_);
        SetTextColor(mem, COL_BLUE);
        TextOutW(mem, pad + S(18), S(174), sp_str.c_str(), static_cast<int>(sp_str.size()));

        SelectObject(mem, font_ui_);
        SetTextColor(mem, COL_MUTED);
        std::wstring tot_s = std::wstring(TRW(L"已加速流量：", L"Forwarded: ")) + format_bytes(stats_.bytes_forwarded.load());
        TextOutW(mem, pad + S(18), S(212), tot_s.c_str(), static_cast<int>(tot_s.size()));

        std::wstring node_s = std::wstring(TRW(L"当前节点：", L"Active CDN: ")) + utf8_to_wide(stats_.get_active_node());
        RECT node_rc{pad + S(18), S(240), pad + S(320), S(264)};
        DrawTextW(mem, node_s.c_str(), -1, &node_rc, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        // Right side 60s speed chart
        int cx = pad + S(330);
        int cy = S(154);
        int cw = w - pad * 2 - S(348);
        int ch = S(108);
        if (cw > S(140)) {
            RECT chart_rc{cx, cy, cx + cw, cy + ch};
            FillRect(mem, &chart_rc, br_edit_);
            HPEN gpen = CreatePen(PS_DOT, 1, RGB(220, 226, 236));
            HGDIOBJ og = SelectObject(mem, gpen);
            for (int i = 1; i <= 3; ++i) {
                int gy = cy + ch * i / 4;
                MoveToEx(mem, cx, gy, nullptr);
                LineTo(mem, cx + cw, gy);
            }
            SelectObject(mem, og);
            DeleteObject(gpen);

            double peak = 5.0;
            for (double v : speed_history_) if (v > peak) peak = v;
            peak = std::ceil(peak * 1.2);

            HPEN lpen = CreatePen(PS_SOLID, std::max(2, S(2)), COL_BLUE);
            HGDIOBJ ol = SelectObject(mem, lpen);
            size_t n = speed_history_.size();
            for (size_t i = 0; i < n; ++i) {
                int px = cx + static_cast<int>(i * (cw - 2) / std::max<size_t>(1, n - 1)) + 1;
                int py = cy + ch - 2 - static_cast<int>((speed_history_[i] / peak) * (ch - S(10)));
                if (i == 0) MoveToEx(mem, px, py, nullptr);
                else LineTo(mem, px, py);
            }
            SelectObject(mem, ol);
            DeleteObject(lpen);

            std::wostringstream pk;
            pk << std::fixed << std::setprecision(0) << peak << L" MB/s";
            SelectObject(mem, font_mono_);
            SetTextColor(mem, COL_MUTED);
            TextOutW(mem, cx + S(8), cy + S(6), pk.str().c_str(), static_cast<int>(pk.str().size()));

            if (cur_speed_mbps_ < 0.01) {
                const wchar_t* hint = nullptr;
                if (cfg_.dns_mode == 1) {
                    hint = TRW(L"纯 DNS 模式不走 PC 转发（此处不统计速度）\nFastly / P2P 流量同样直连不走 PC 转发",
                               L"Direct SmartDNS bypasses PC (speed not metered)\nFastly & P2P traffic also bypass PC");
                } else if (cfg_.dns_mode == 2) {
                    hint = TRW(L"DNS+SNI 模式：仅统计经 PC 转发的 Akamai 流量\n纯 DNS / Fastly / P2P 流量直连不走 PC 转发",
                               L"DNS+SNI: meters Akamai (:443) relay only\nDirect DNS / Fastly / P2P traffic bypasses PC");
                } else {
                    hint = TRW(L"HTTP 代理模式：若无速率显示，请确认 Switch 已开启代理 (:8080)\n纯 DNS / P2P 流量不走 PC 转发",
                               L"HTTP Proxy: enable Proxy (:8080) on Switch to meter traffic\nDirect DNS / P2P traffic bypasses PC");
                }
                RECT hint_rc{cx + S(12), cy + S(24), cx + cw - S(12), cy + ch - S(8)};
                SelectObject(mem, font_ui_);
                SetTextColor(mem, COL_MUTED);
                DrawTextW(mem, hint, -1, &hint_rc, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
            }
        }

        // Log section title
        RECT lv_rc{};
        GetWindowRect(list_nodes_, &lv_rc);
        POINT pt{lv_rc.left, lv_rc.bottom};
        ScreenToClient(hwnd_, &pt);
        SelectObject(mem, font_bold_);
        SetTextColor(mem, COL_MUTED);
        const wchar_t* log_hdr = TRW(L"实时运行日志", L"Live Activity Log");
        TextOutW(mem, pad, pt.y + S(10), log_hdr, static_cast<int>(wcslen(log_hdr)));

        BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old_bmp);
        DeleteObject(bmp);
        DeleteDC(mem);
    }

    LRESULT wnd_proc(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_CREATE:
            create_controls();
            return 0;
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) {
                ShowWindow(hwnd_, SW_HIDE);
            } else {
                layout_controls(LOWORD(lp), HIWORD(lp));
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd_, &ps);
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            paint_main(hdc, rc);
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_DRAWITEM:
            draw_owner_button(reinterpret_cast<DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, COL_TEXT);
            SetBkColor(hdc, COL_BG);
            return reinterpret_cast<LRESULT>(br_bg_);
        }
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, COL_TEXT);
            SetBkColor(hdc, COL_EDIT_BG);
            return reinterpret_cast<LRESULT>(br_edit_);
        }
        case WM_TIMER:
            if (wp == TIMER_STATS) {
                uint64_t now_b = stats_.bytes_forwarded.load(std::memory_order_relaxed);
                uint64_t diff = (now_b >= last_bytes_) ? (now_b - last_bytes_) : 0;
                last_bytes_ = now_b;
                cur_speed_mbps_ = static_cast<double>(diff) / (1024.0 * 1024.0);
                speed_history_.pop_front();
                speed_history_.push_back(cur_speed_mbps_);
                RECT inv{0, S(138), 4000, S(280)};
                InvalidateRect(hwnd_, &inv, FALSE);
            }
            return 0;
        case WM_APP_LOG:
            flush_logs();
            return 0;
        case WM_APP_NODES:
            refresh_nodes_list();
            return 0;
        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lp);
            if (nm->idFrom == ID_LIST_NODES && nm->code == NM_DBLCLK) {
                std::string ip = selected_node_ip();
                if (!ip.empty()) {
                    pool_.set_pinned(ip);
                    log_info(std::string(TRS("[UI] 已锁定 CDN 节点: ", "[UI] Pinned CDN node: ")) + ip);
                }
            }
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            switch (id) {
            case ID_BTN_DISCOVER:
                if (cbs_.on_discover) cbs_.on_discover();
                break;
            case ID_BTN_BENCH:
                if (cbs_.on_benchmark) cbs_.on_benchmark();
                break;
            case ID_BTN_COPY_IP: {
                std::string txt = lan_ip_ + ":" + std::to_string(cfg_.proxy_port);
                if (OpenClipboard(hwnd_)) {
                    EmptyClipboard();
                    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, txt.size() + 1);
                    if (hg) {
                        memcpy(GlobalLock(hg), txt.c_str(), txt.size() + 1);
                        GlobalUnlock(hg);
                        SetClipboardData(CF_TEXT, hg);
                    }
                    CloseClipboard();
                }
                log_info(std::string(TRS("[UI] 已复制 Switch 代理地址到剪贴板: ", "[UI] Copied Switch proxy address: ")) + txt);
                break;
            }
            case ID_BTN_FIREWALL:
                ShowWindow(hwnd_, SW_HIDE);
                break;
            case ID_BTN_LANG:
                I18n::set(I18n::is_en() ? Lang::Zh : Lang::En);
                cfg_.language = I18n::is_en() ? "en" : "zh";
                if (cbs_.on_save_config) cbs_.on_save_config();
                apply_language();
                refresh_nodes_list();
                break;
            case ID_CHK_PIN: {
                if (pin_checked_) {
                    pool_.set_pinned("");
                    pin_checked_ = false;
                    InvalidateRect(chk_pin_, nullptr, TRUE);
                    log_info(TRS("[UI] 已取消节点锁定（恢复自动择优）", "[UI] Unpinned node (auto-select restored)"));
                } else {
                    std::string ip = selected_node_ip();
                    if (ip.empty()) {
                        auto snap = pool_.snapshot();
                        if (!snap.empty()) ip = snap[0].ip;
                    }
                    if (!ip.empty()) {
                        pool_.set_pinned(ip);
                        pin_checked_ = true;
                        InvalidateRect(chk_pin_, nullptr, TRUE);
                        log_info(std::string(TRS("[UI] 已锁定节点: ", "[UI] Pinned node: ")) + ip);
                    }
                }
                refresh_nodes_list();
                break;
            }
            case ID_COMBO_REGION:
                if (HIWORD(wp) == CBN_SELCHANGE) {
                    static const char* codes[] = {"AUTO", "HK", "JP", "KR", "TW", "SG", "US"};
                    int idx = static_cast<int>(SendMessageW(combo_region_, CB_GETCURSEL, 0, 0));
                    if (idx >= 0 && idx < 7) {
                        cfg_.region_pref = codes[idx];
                        pool_.set_region_pref(cfg_.region_pref);
                        if (cbs_.on_save_config) cbs_.on_save_config();
                        log_info(std::string(TRS("[Region] 已切换优先地区: ", "[Region] Preferred region set to: ")) + cfg_.region_pref);
                    }
                }
                break;
            case ID_BTN_CLEAR_LOG:
                SetWindowTextW(edit_log_, L"");
                break;
            case ID_CHK_AUTOSCROLL:
                autoscroll_ = !autoscroll_;
                InvalidateRect(chk_autoscroll_, nullptr, TRUE);
                break;
            case ID_COMBO_DNS_MODE:
                if (HIWORD(wp) == CBN_SELCHANGE) {
                    int mode = static_cast<int>(SendMessageW(combo_dns_mode_, CB_GETCURSEL, 0, 0));
                    if (mode >= 0 && mode <= 2 && cbs_.on_set_dns_mode) {
                        if (!cbs_.on_set_dns_mode(mode)) {
                            SendMessageW(combo_dns_mode_, CB_SETCURSEL, std::clamp(cfg_.dns_mode, 0, 2), 0);
                        }
                    }
                }
                break;
            case ID_TRAY_SHOW:
                ShowWindow(hwnd_, SW_SHOW);
                ShowWindow(hwnd_, SW_RESTORE);
                SetForegroundWindow(hwnd_);
                break;
            case ID_TRAY_DISCOVER:
                if (cbs_.on_discover) cbs_.on_discover();
                break;
            case ID_TRAY_EXIT:
                DestroyWindow(hwnd_);
                break;
            }
            return 0;
        }
        case WM_APP_TRAY:
            if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP) {
                ShowWindow(hwnd_, SW_SHOW);
                ShowWindow(hwnd_, SW_RESTORE);
                SetForegroundWindow(hwnd_);
            } else if (lp == WM_RBUTTONUP) {
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, TRW(L"显示主界面", L"Show Window"));
                AppendMenuW(menu, MF_STRING, ID_TRAY_DISCOVER, TRW(L"采集并测速节点", L"Discover Nodes"));
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, TRW(L"退出", L"Exit"));
                POINT pt{};
                GetCursorPos(&pt);
                SetForegroundWindow(hwnd_);
                TrackPopupMenu(menu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd_, nullptr);
                DestroyMenu(menu);
            }
            return 0;
        case WM_ENDSESSION:
            if (wp) DestroyWindow(hwnd_);
            return 0;
        case WM_CLOSE:
            ShowWindow(hwnd_, SW_HIDE);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd_, TIMER_STATS);
            remove_tray_icon();
            if (cbs_.on_exit) cbs_.on_exit();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }
};

} // namespace ssp
