#pragma once

#include "logger.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <shared_mutex>
#include <string>
#include <vector>

namespace ssp {

class DomainRouter {
public:
    DomainRouter() {
        load_defaults();
    }

    void load_defaults() {
        std::unique_lock<std::shared_mutex> lk(mu_);
        rules_.clear();
        // Nintendo Switch 1 (a1822.d.akamai.net) & Switch 2 (a1837.d.akamai.net / a1370.b.akamai.net)
        // Only match verified Akamai CDN hosts — do NOT wildcard *.d4c.srv.nintendo.net because
        // Nintendo serves some Switch 2 shards (e.g. atum-5a8.p01.lp1.d4c.srv.nintendo.net) on Fastly!
        const char* defaults[] = {
            "atum.p01.lp1.d4c.srv.nintendo.net",
            "veer.p01.lp1.d4c.srv.nintendo.net",
            "atum.hac.lp1.d4c.nintendo.net",
            "atum-eda.hac.lp1.d4c.nintendo.net",
            "atum-4ever.hac.lp1.d4c.nintendo.net",
            "veer.hac.lp1.d4c.nintendo.net"
        };
        for (const char* d : defaults) rules_.push_back(to_lower(d));
    }

    void ensure_config_file(const std::string& path) {
        std::ifstream test(path);
        if (!test.good()) {
            std::ofstream ofs(path);
            if (ofs) {
                ofs << "# SwitchSmartProxy Accelerated Akamai Game Download Domains (Nintendo Switch 1 & 2)\n"
                    << "# Note: Do NOT add *.d4c.srv.nintendo.net (Fastly shards like atum-5a8 must pass direct!)\n"
                    << "# One domain or wildcard (*.example.com) per line. Lines starting with # are ignored.\n"
                    << "atum.p01.lp1.d4c.srv.nintendo.net\n"
                    << "veer.p01.lp1.d4c.srv.nintendo.net\n"
                    << "atum.hac.lp1.d4c.nintendo.net\n"
                    << "atum-eda.hac.lp1.d4c.nintendo.net\n"
                    << "atum-4ever.hac.lp1.d4c.nintendo.net\n"
                    << "veer.hac.lp1.d4c.nintendo.net\n";
            }
            return;
        }
        load_from_file(path);
    }

    void load_from_file(const std::string& path) {
        std::ifstream ifs(path);
        if (!ifs) return;
        std::vector<std::string> loaded;
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.erase(line.begin());
            while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            std::string low = to_lower(line);
            // Guard against legacy wildcards that mistakenly hijack Fastly/non-Akamai shards (e.g. atum-5a8)
            if (low == "*.d4c.srv.nintendo.net" || low == "*.d4c.nintendo.net") continue;
            loaded.push_back(std::move(low));
        }
        if (!loaded.empty()) {
            std::unique_lock<std::shared_mutex> lk(mu_);
            rules_ = std::move(loaded);
        }
    }

    bool should_accelerate(const std::string& host) const {
        std::string h = to_lower(host);
        // Strip optional :port
        size_t colon = h.find(':');
        if (colon != std::string::npos) h = h.substr(0, colon);
        if (!h.empty() && h.back() == '.') h.pop_back();

        std::shared_lock<std::shared_mutex> lk(mu_);
        for (const auto& rule : rules_) {
            if (rule == h) return true;
            if (rule.size() > 2 && rule[0] == '*' && rule[1] == '.') {
                std::string suffix = rule.substr(1); // ".d4c.nintendo.net"
                if (h.size() > suffix.size() &&
                    h.compare(h.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    return true;
                }
            }
        }
        return false;
    }

    size_t rule_count() const {
        std::shared_lock<std::shared_mutex> lk(mu_);
        return rules_.size();
    }

private:
    mutable std::shared_mutex mu_;
    std::vector<std::string> rules_;

    static std::string to_lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }
};

} // namespace ssp
