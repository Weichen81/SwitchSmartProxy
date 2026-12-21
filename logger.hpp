#pragma once

#include <chrono>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace ssp {

class Logger {
public:
    using SinkFn = std::function<void(const std::string&)>;

    static Logger& instance() {
        static Logger inst;
        return inst;
    }

    void set_sink(SinkFn fn) {
        std::lock_guard<std::mutex> lk(mu_);
        sink_ = std::move(fn);
    }

    void set_console_echo(bool enabled) {
        std::lock_guard<std::mutex> lk(mu_);
        console_echo_ = enabled;
    }

    void enable_file_logging(const std::string& path, size_t max_bytes = 5 * 1024 * 1024) {
        std::lock_guard<std::mutex> lk(mu_);
        log_path_ = path;
        max_file_bytes_ = max_bytes;
        open_log_file_locked(true);
    }

    void log(const std::string& msg) {
        auto now = std::chrono::system_clock::now();
        std::time_t tt = std::chrono::system_clock::to_time_t(now);
        std::tm local_tm{};
        localtime_s(&local_tm, &tt);

        std::ostringstream oss;
        oss << "[" << std::setfill('0')
            << std::setw(2) << local_tm.tm_hour << ":"
            << std::setw(2) << local_tm.tm_min << ":"
            << std::setw(2) << local_tm.tm_sec << "] " << msg;
        std::string line = oss.str();

        SinkFn sink_copy;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (console_echo_) {
                std::cout << line << "\n";
                std::cout.flush();
            }
            if (file_.is_open()) {
                file_ << line << "\n";
                file_.flush();
                written_bytes_ += line.size() + 1;
                if (written_bytes_ >= max_file_bytes_) {
                    rotate_log_file_locked();
                }
            }
            history_.push_back(line);
            if (history_.size() > 600) history_.pop_front();
            sink_copy = sink_;
        }
        if (sink_copy) sink_copy(line);
    }

    std::vector<std::string> snapshot() {
        std::lock_guard<std::mutex> lk(mu_);
        return {history_.begin(), history_.end()};
    }

    void clear_history() {
        std::lock_guard<std::mutex> lk(mu_);
        history_.clear();
    }

private:
    void open_log_file_locked(bool write_banner) {
        if (file_.is_open()) file_.close();
        if (log_path_.empty()) return;

        {
            std::ifstream check(log_path_, std::ios::binary | std::ios::ate);
            if (check.is_open()) {
                auto sz = static_cast<size_t>(check.tellg());
                check.close();
                if (sz >= max_file_bytes_) {
                    std::string bak = log_path_ + ".old";
                    std::remove(bak.c_str());
                    std::rename(log_path_.c_str(), bak.c_str());
                    written_bytes_ = 0;
                } else {
                    written_bytes_ = sz;
                }
            } else {
                written_bytes_ = 0;
            }
        }

        file_.open(log_path_, std::ios::out | std::ios::app | std::ios::binary);
        if (file_.is_open() && write_banner) {
            auto now = std::chrono::system_clock::now();
            std::time_t tt = std::chrono::system_clock::to_time_t(now);
            std::tm tm_now{};
            localtime_s(&tm_now, &tt);
            std::ostringstream b;
            b << "\n=== SwitchSmartProxy Session " << std::setfill('0')
              << (tm_now.tm_year + 1900) << "-" << std::setw(2) << (tm_now.tm_mon + 1) << "-"
              << std::setw(2) << tm_now.tm_mday << " " << std::setw(2) << tm_now.tm_hour << ":"
              << std::setw(2) << tm_now.tm_min << ":" << std::setw(2) << tm_now.tm_sec << " ===\n";
            std::string banner = b.str();
            file_ << banner;
            file_.flush();
            written_bytes_ += banner.size();
        }
    }

    void rotate_log_file_locked() {
        if (file_.is_open()) file_.close();
        std::string bak = log_path_ + ".old";
        std::remove(bak.c_str());
        std::rename(log_path_.c_str(), bak.c_str());
        written_bytes_ = 0;
        file_.open(log_path_, std::ios::out | std::ios::trunc | std::ios::binary);
    }

    std::mutex mu_;
    std::deque<std::string> history_;
    SinkFn sink_;
    bool console_echo_ = false;
    std::string log_path_;
    std::ofstream file_;
    size_t written_bytes_ = 0;
    size_t max_file_bytes_ = 5 * 1024 * 1024;
};

inline void log_info(const std::string& msg) {
    Logger::instance().log(msg);
}

inline void log_warn(const std::string& msg) {
    Logger::instance().log("[WARN] " + msg);
}

inline void log_error(const std::string& msg) {
    Logger::instance().log("[ERROR] " + msg);
}

} // namespace ssp
