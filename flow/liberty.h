#pragma once
// Liberty files: their nested groups, and the boolean expressions in them (a cell's function, a when, a next_state)
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace flow {

// ── A Liberty file, read as nested groups: enough to find a cell's pins and timing tables ───────────────────────────────
struct LibGroup {
    std::string type, arg;
    std::map<std::string, std::string> attrs;     // simple attributes, quotes removed
    std::map<std::string, std::string> complex;  // index_1 (...), values (...): the text between the parentheses
    std::vector<LibGroup> groups;
    size_t end = 0;  // where its closing brace is in the text
};

struct LibReader {
    const std::string& t;
    size_t i = 0;
    void space() {
        for (;;) {
            while (i < t.size() && (std::isspace((unsigned char)t[i]) || (t[i] == '\\' && i + 1 < t.size() && (t[i + 1] == '\n' || t[i + 1] == '\r')))) ++i;
            if (t.compare(i, 2, "/*") == 0) {
                const size_t e = t.find("*/", i + 2);
                i = e == std::string::npos ? t.size() : e + 2;
            } else if (t.compare(i, 2, "//") == 0) {
                while (i < t.size() && t[i] != '\n') ++i;
            } else {
                return;
            }
        }
    }
    std::string word() {
        space();
        const size_t b = i;
        while (i < t.size() && (std::isalnum((unsigned char)t[i]) || t[i] == '_' || t[i] == '.' || t[i] == '-' || t[i] == '!')) ++i;
        return t.substr(b, i - b);
    }
    std::string until(char end) {  // up to an unquoted end, which is consumed
        std::string out;
        bool quoted = false;
        for (; i < t.size(); ++i) {
            if (t[i] == '"') quoted = !quoted;
            else if (!quoted && t[i] == end) return ++i, out;
            if (t[i] == '\\' && i + 1 < t.size() && (t[i + 1] == '\n' || t[i + 1] == '\r')) continue;
            out += t[i];
        }
        throw std::runtime_error("Liberty: unterminated, expected '" + std::string(1, end) + "'");
    }
    static std::string unquote(std::string v) {
        v.erase(0, v.find_first_not_of(" \t\r\n"));
        v.erase(v.find_last_not_of(" \t\r\n") + 1);
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        return v;
    }
    LibGroup group() {  // at "type (arg) {"
        LibGroup g;
        g.type = word();
        space();
        if (i >= t.size() || t[i] != '(') throw std::runtime_error("Liberty: expected ( after " + g.type);
        ++i;
        g.arg = unquote(until(')'));
        space();
        if (i >= t.size() || t[i] != '{') throw std::runtime_error("Liberty: expected { after " + g.type + " (" + g.arg + ")");
        ++i;
        for (;;) {
            space();
            if (i >= t.size()) throw std::runtime_error("Liberty: group " + g.type + " (" + g.arg + ") is not closed");
            if (t[i] == '}') return g.end = i++, g;
            const size_t at = i;
            const std::string name = word();
            if (name.empty()) throw std::runtime_error("Liberty: unexpected '" + std::string(1, t[i]) + "' in " + g.type + " (" + g.arg + ")");
            space();
            if (t[i] == ':') {
                ++i;
                g.attrs[name] = unquote(until(';'));
            } else if (t[i] == '(') {
                ++i;
                const std::string args = until(')');
                space();
                if (i < t.size() && t[i] == '{') {
                    i = at;
                    g.groups.push_back(group());
                } else {
                    if (i < t.size() && t[i] == ';') ++i;
                    g.complex[name] = args;
                }
            } else {
                throw std::runtime_error("Liberty: expected : or ( after " + name);
            }
        }
    }
};

inline std::vector<double> numbers(const std::string& text) {
    std::vector<double> out;
    std::string cleaned = text;
    for (char& ch : cleaned)
        if (ch == '"' || ch == ',' || ch == '\\') ch = ' ';
    std::istringstream in(cleaned);
    for (double v; in >> v;) out.push_back(v);
    return out;
}

// A Liberty file's text, gzipped (.gz) or not
inline std::string libertyText(const std::string& file) {
    if (file.size() < 3 || file.compare(file.size() - 3, 3, ".gz") != 0) {
        std::ifstream in(file);
        if (!in) throw std::invalid_argument("cannot read Liberty " + file);
        return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
    }
    std::string quoted = "'", out;
    for (const char ch : file) quoted += ch == '\'' ? std::string("'\\''") : std::string(1, ch);
    std::unique_ptr<FILE, int (*)(FILE*)> pipe(popen(("gzip -dc " + quoted + "' 2>/dev/null").c_str(), "r"), pclose);
    std::vector<char> buffer(1 << 16);
    for (size_t n; pipe && (n = std::fread(buffer.data(), 1, buffer.size(), pipe.get())) > 0;) out.append(buffer.data(), n);
    if (out.empty()) throw std::invalid_argument("cannot read Liberty " + file);
    return out;
}

// The cell's group in a Liberty file, or nothing when it has no such cell
inline std::optional<LibGroup> libertyCell(const std::string& file, const std::string& cell) {
    const std::string text = libertyText(file);
    std::smatch m;
    if (!std::regex_search(text, m, std::regex("\\bcell\\s*\\(\\s*\"?" + cell + "\"?\\s*\\)\\s*\\{"))) return std::nullopt;
    LibReader r{text, size_t(m.position(0))};
    return r.group();
}

// Every cell of some Liberty files, by name; the first file that has one gives it
inline std::map<std::string, LibGroup> libertyCells(const std::vector<std::string>& files) {
    std::map<std::string, LibGroup> out;
    for (const auto& file : files) {
        const std::string text = libertyText(file);
        for (size_t at = 0; (at = text.find("cell", at)) != std::string::npos;) {  // cell ( name ) {, not test_cell or cell_rise
            const size_t open = text.find_first_not_of(" \t", at + 4), close = open == std::string::npos ? open : text.find(')', open);
            const bool word = !at || (!std::isalnum((unsigned char)text[at - 1]) && text[at - 1] != '_');
            const size_t brace = close == std::string::npos ? close : text.find_first_not_of(" \t\r\n", close + 1);
            if (!word || open == std::string::npos || text[open] != '(' || brace == std::string::npos || text[brace] != '{') {
                at += 4;
                continue;
            }
            LibReader r{text, at};
            LibGroup g = r.group();
            at = r.i;
            std::string name = g.arg;
            name.erase(std::remove_if(name.begin(), name.end(), [](char ch) { return ch == '"' || std::isspace((unsigned char)ch); }), name.end());
            out.try_emplace(name, std::move(g));
        }
    }
    return out;
}

// A Liberty boolean expression's value: ! and ', & * or nothing, ^, + |, brackets, 0 and 1; a name with no value throws std::out_of_range
struct Logic {
    const std::string& t;
    const std::map<std::string, bool>& of;
    size_t i = 0;
    char next() {
        while (i < t.size() && std::isspace((unsigned char)t[i])) ++i;
        return i < t.size() ? t[i] : '\0';
    }
    bool sum() {
        bool v = product();
        for (char ch; (ch = next()) == '+' || ch == '|';) ++i, v = product() || v;
        return v;
    }
    bool product() {
        bool v = parity();
        for (char ch; (ch = next()) == '*' || ch == '&' || ch == '(' || ch == '!' || std::isalnum((unsigned char)ch) || ch == '_';) {
            if (ch == '*' || ch == '&') ++i;
            v = parity() && v;
        }
        return v;
    }
    bool parity() {
        bool v = literal();
        while (next() == '^') ++i, v = literal() != v;
        return v;
    }
    bool literal() {
        bool v;
        const char ch = next();
        if (ch == '!') return ++i, !literal();
        if (ch == '(') {
            ++i;
            v = sum();
            if (next() != ')') throw std::invalid_argument("expected ) in " + t);
            ++i;
        } else {
            const size_t b = i;
            while (i < t.size() && (std::isalnum((unsigned char)t[i]) || t[i] == '_')) ++i;
            if (i == b) throw std::invalid_argument("cannot read the expression " + t);
            const std::string name = t.substr(b, i - b);
            v = name == "1" || (name != "0" && of.at(name));
        }
        while (next() == '\'') ++i, v = !v;
        return v;
    }
};
inline bool logic(const std::string& expression, const std::map<std::string, bool>& of) {
    Logic l{expression, of};
    const bool v = l.sum();
    if (l.next()) throw std::invalid_argument("cannot read the expression " + expression);
    return v;
}

}  // namespace flow
