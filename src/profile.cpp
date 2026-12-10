#include "profile.hpp"

#include <cstdlib>
#include <cstring>

namespace gaiji {

static std::string trim(const std::string &s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) b++;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) e--;
    return s.substr(b, e - b);
}

static bool starts_with(const std::string &s, const char *p) {
    size_t n = strlen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}

static void split_packages(const std::string &v, std::vector<std::string> *out) {
    std::string cur;
    for (char c : v) {
        if (c == ',' || c == ' ' || c == ';') {
            if (!cur.empty()) out->push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out->push_back(cur);
}

size_t Profile::parse(const std::string &text) {
    size_t n = 0;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = trim(text.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        if (k.empty()) continue;
        raw[k] = v;
        n++;

        if (starts_with(k, "prop.")) {
            std::string name = k.substr(5);
            if (name == "remap_mode") {
                remap_file = (v == "file");
            } else {
                props[name] = v;
            }
        } else if (starts_with(k, "build.")) {
            build[k.substr(6)] = v;
        } else if (starts_with(k, "version.")) {
            version[k.substr(8)] = v;
        } else if (starts_with(k, "partition.")) {
            partition[k.substr(10)] = v;
        } else if (starts_with(k, "java.")) {
            java[k.substr(5)] = v;
        } else if (starts_with(k, "settings.")) {
            settings[k.substr(9)] = v;
        } else if (k == "app.packages") {
            split_packages(v, &packages);
        } else if (k == "app.close_after") {
            close_after = (v == "1" || v == "true");
        }
    }
    return n;
}

bool Profile::matchesProcess(const std::string &proc_name) const {
    if (packages.empty()) return true;
    for (const auto &p : packages) {
        if (p.empty()) continue;
        if (proc_name.compare(0, p.size(), p) == 0) return true;
    }
    return false;
}

std::string Profile::get(const std::string &key, const std::string &def) const {
    auto it = raw.find(key);
    return it == raw.end() ? def : it->second;
}

} // namespace gaiji
