#include "compile.hpp"
#include <regex>

namespace bh {
namespace {
constexpr char Mark = '\x01';
bool full(const std::string& p) { return p.size() > 2 && isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '\\' || p[2] == '/'); }
std::string back(std::string s) { for (auto& c : s) if (c == '/') c = '\\'; return s; }
// The full path, without . and .., as text only.
std::string clean(const std::string& cwd, const std::string& p) {
    auto s = back(p);
    if (s.starts_with("\\") || (s.size() > 1 && s[1] == ':' && !full(s))) throw Local("a path without its drive or folder");
    if (!full(s)) s = cwd + "\\" + s;
    std::vector<std::string> parts;
    size_t at = 3;
    while (at <= s.size()) {
        auto end = std::min(s.find('\\', at), s.size());
        auto part = s.substr(at, end - at); at = end + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") { if (!parts.empty()) parts.pop_back(); continue; }
        parts.push_back(part);
    }
    std::string out = s.substr(0, 2);
    for (auto& x : parts) out += "\\" + x;
    if (parts.empty()) out += "\\";
    return out;
}
std::string parent(const std::string& p) { auto at = p.find_last_of('\\'); return at == std::string::npos ? p : p.substr(0, at); }
std::string leaf(const std::string& p) { auto at = p.find_last_of("\\/"); return at == std::string::npos ? p : p.substr(at + 1); }

// Options that decide the code or the messages and name no file. One that isn't here keeps the compile at home.
const std::regex& known() {
    static const std::regex r(
        "EH[scar-]{1,6}|O[12dxs]|O[tsgiy]-?|Ob[0-3]|O[12dxsitygb0-3]{1,8}-?|G[RSywFALTdrvzZhH]-?|Gs\\d{0,9}|GX-?|M[DT]d?|J|Z[acel]|Zp\\d{0,2}|"
        "Zc:\\w+(?:[+-]|:\\w+)?|std:c(?:\\+\\+)?\\w{2,9}|permissive-?|arch:[\\w.]{3,10}|fp:[\\w-]+|favor:\\w+|guard:(?:cf|ehcont)-?|volatile:(?:iso|ms)|bigobj|utf-8|"
        "source-charset:[\\w.-]+|execution-charset:[\\w.-]+|await(?::strict)?|openmp(?::(?:llvm|experimental))?-?|Qpar-?|Qspectre(?:-load(?:-cf)?)?-?|Qvec-report:[12]|"
        "jumptablerdata|Brepro|W[0-4X]|WX-|Wall|w|w[deo1-4]\\d{4,5}|external:W[0-4]|external:anglebrackets|external:templates-|diagnostics:(?:classic|column|caret)|"
        "constexpr:\\w+\\d*|validate-charset-?|sdl-?|RTC[1csu]{1,3}|fsanitize=address|d2[\\w:-]+|hotpatch");
    return r;
}
std::vector<std::string> split(const std::string& s, char by) {
    std::vector<std::string> out; size_t at = 0;
    while (at <= s.size()) { auto end = std::min(s.find(by, at), s.size()); if (end > at) out.push_back(s.substr(at, end - at)); at = end + 1; }
    return out;
}
// A response file: words, quotes, and backslashes before quotes, as the compiler reads them.
std::vector<std::string> words(const std::string& text) {
    std::vector<std::string> out; std::string cur; bool in = false, any = false; size_t slashes = 0;
    auto flush = [&] { cur.append(slashes, '\\'); slashes = 0; };
    for (char c : text) {
        if (c == '\\') { ++slashes; any = true; continue; }
        if (c == '"') { cur.append(slashes / 2, '\\'); bool plain = slashes % 2; slashes = 0; if (plain) cur += '"'; else in = !in; any = true; continue; }
        flush();
        if (!in && isspace((unsigned char)c)) { if (any) out.push_back(std::exchange(cur, {})); any = false; continue; }
        cur += c; any = true;
    }
    flush(); if (any) out.push_back(cur);
    return out;
}
bool stamp(const std::string& p, uint64_t& size, int64_t& time, bool* folder = nullptr) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(wide(p).c_str(), GetFileExInfoStandard, &d)) return false;
    size = uint64_t(d.nFileSizeHigh) << 32 | d.nFileSizeLow; time = int64_t(d.ftLastWriteTime.dwHighDateTime) << 32 | d.ftLastWriteTime.dwLowDateTime;
    bool dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    if (folder) *folder = dir;
    return folder || !dir;
}
}

Plan readCommand(const Request& r) {
    Plan p;
    for (auto* v : {"CL", "_CL_"}) if (auto it = r.env.find(v); it != r.env.end() && !it->second.empty()) throw Local(std::string("the variable ") + v + " is set");
    if (auto it = r.env.find("VSLANG"); it != r.env.end() && !it->second.empty() && it->second != "1033") throw Local("the compiler's messages are not in English");
    p.cwd = clean("", back(r.cwd));
    need(!r.args.empty(), "No compiler");
    p.compiler = clean(p.cwd, r.args[0]);
    if (lower(leaf(p.compiler)) != "cl.exe") throw Local("only Microsoft's compiler is sent to helpers");
    std::vector<std::string> args;
    for (size_t i = 1; i < r.args.size(); ++i) {
        if (r.args[i].starts_with("@")) {
            auto text = slurp(path(clean(p.cwd, r.args[i].substr(1))));
            if (!text) throw Local("its response file can't be read");
            if (text->starts_with("\xff\xfe")) { std::wstring w((text->size() - 2) / 2, 0); std::memcpy(w.data(), text->data() + 2, w.size() * 2); *text = utf8(w); }
            else if (text->starts_with("\xef\xbb\xbf")) text->erase(0, 3);
            for (auto& a : words(*text)) args.push_back(a);
        } else args.push_back(r.args[i]);
    }
    bool compiles = false, preprocessor = false; std::string object, typed;
    auto file = [&](const std::string& s, char kind) {
        if (!p.sourceArg.empty()) throw Local("it names more than one source");
        p.sourceArg = s; if (kind) typed = kind;
    };
    auto dir = [&](const std::string& option, const std::string& s) { p.pre.push_back(option); p.pre.push_back(Mark + s); };
    for (size_t i = 0; i < args.size(); ++i) {
        auto& a = args[i];
        if (a.empty()) continue;
        if (a[0] != '/' && a[0] != '-') { file(a, 0); continue; }
        std::string o = a.substr(1);
        // The value of an option that may stand in the next word.
        auto value = [&](size_t n) { if (o.size() > n) return o.substr(n); if (++i >= args.size()) throw Local("an option without its value"); return args[i]; };
        if (o == "c") compiles = true;
        else if (o == "nologo" || o == "FS" || o.starts_with("MP") || o.starts_with("cgthreads") || o == "FC-") {}
        else if (o == "showIncludes") p.notes = true;
        else if (o == "TP" || o == "TC") typed = o[1];
        else if (o.starts_with("Tp") || o.starts_with("Tc")) { char k = o[1] == 'p' ? 'P' : 'C'; file(value(2), k); }
        else if (o.starts_with("Fo")) { object = value(o.starts_with("Fo:") ? 3 : 2); }
        else if (o.starts_with("Fd")) { if (o == "Fd") ++i; }
        else if (o.starts_with("I")) dir("/I", value(1));
        else if (o.starts_with("external:I")) dir("/external:I", value(10));
        else if (o.starts_with("FI")) dir("/FI", value(2));
        else if (o.starts_with("D") || o.starts_with("U")) { std::string k = "/" + o.substr(0, 1); auto v = value(1); p.pre.push_back(k + v); }
        else if (o == "X") preprocessor = true;
        else if (o == "P" || o == "E" || o == "EP") throw Local("it only preprocesses");
        else if (o == "Zi" || o == "ZI" || o == "Z7") throw Local("it keeps debug information (/" + o + ")");   // the compiler can't write it in the box
        else if (o.starts_with("Y") || o.starts_with("Fp")) throw Local("it uses a precompiled header");
        else if (std::regex_match(o, known())) p.gen.push_back("/" + o);
        else throw Local("the option /" + o);
    }
    if (!compiles) throw Local("it isn't a compile");
    if (p.sourceArg.empty()) throw Local("it names no source");
    p.source = clean(p.cwd, p.sourceArg);
    auto kind = lower(fs::path(path(p.source)).extension().string());
    if (typed.empty()) {
        if (kind == ".cpp" || kind == ".cxx" || kind == ".cc") typed = "P"; else if (kind == ".c") typed = "C"; else throw Local("a source of kind " + kind);
    }
    p.cpp = typed == "P";
    auto stem = leaf(p.source); stem = stem.substr(0, stem.find_last_of('.')) + ".obj";
    if (object.empty()) p.object = clean(p.cwd, stem);
    else if (object.back() == '\\' || object.back() == '/') p.object = clean(p.cwd, object + stem);
    else { p.object = clean(p.cwd, object); if (leaf(p.object).find('.') == std::string::npos) p.object += ".obj"; }
    if (!preprocessor) if (auto it = r.env.find("INCLUDE"); it != r.env.end()) for (auto& d : split(it->second, ';')) if (full(back(d))) p.system.push_back(back(d));
    if (!preprocessor) if (auto it = r.env.find("EXTERNAL_INCLUDE"); it != r.env.end()) for (auto& d : split(it->second, ';')) if (full(back(d))) p.external.push_back(back(d));
    p.name = hex(hashOf(lower(p.source) + "\n" + lower(p.object))).substr(0, 32);
    return p;
}
json Plan::wire() const {
    return {{"cwd", cwd}, {"source", sourceArg}, {"cpp", cpp}, {"notes", notes}, {"pre", pre}, {"gen", gen}, {"system", system}, {"external", external}, {"name", name}};
}

// ---- the files at home ----
namespace {
bool space(char c) { return c == ' ' || c == '\t' || c == '\f' || c == '\v'; }
}
Files::InfoPtr Files::info(const std::string& p) {
    auto key = lower(p);
    uint64_t size; int64_t time;
    if (!stamp(p, size, time)) return nullptr;
    { std::lock_guard l(m); auto it = infos.find(key); if (it != infos.end() && it->second->size == size && it->second->time == time) return it->second; }
    auto text = slurp(path(p));
    uint64_t size2; int64_t time2;
    if (!text || !stamp(p, size2, time2) || size2 != size || time2 != time || text->size() != size) throw Local("a file it reads is being changed: " + leaf(p));
    auto out = std::make_shared<Info>();
    out->size = size; out->time = time; out->hash = hashOf(*text);
    // Every #include line counts, whatever #if or comment it stands in: too many files do no harm, a missing one does.
    auto quoted = [](std::string_view s) -> std::optional<Include> {
        if (s.empty() || (s[0] != '"' && s[0] != '<')) return {};
        auto end = s.find(s[0] == '"' ? '"' : '>', 1);
        if (end == std::string_view::npos || end == 1) return {};
        return Include{s[0], std::string(s.substr(1, end - 1))};
    };
    const auto& t = *text;
    for (size_t at = t.find('#'); at != std::string::npos; at = t.find('#', at + 1)) {
        size_t b = at; while (b && space(t[b - 1])) --b;
        size_t k = at + 1; while (k < t.size() && space(t[k])) ++k;
        size_t e = k; while (e < t.size() && (isalnum((unsigned char)t[e]) || t[e] == '_')) ++e;
        std::string_view word(t.data() + k, e - k);
        bool inc = word == "include" || word == "include_next" || word == "embed", def = word == "define";
        if (!inc && !def) continue;
        while (e < t.size() && space(t[e])) ++e;
        std::string_view rest(t.data() + e, std::min(t.find('\n', e), t.size()) - e);
        if (inc) {
            if (auto q = quoted(rest)) out->includes.push_back(*q);
            else { size_t n = 0; while (n < rest.size() && (isalnum((unsigned char)rest[n]) || rest[n] == '_')) ++n; if (n) out->includes.push_back({'m', std::string(rest.substr(0, n))}); }
        } else {
            size_t n = 0; while (n < rest.size() && (isalnum((unsigned char)rest[n]) || rest[n] == '_')) ++n;
            auto name = std::string(rest.substr(0, n)); while (n < rest.size() && space(rest[n])) ++n;
            if (auto q = quoted(rest.substr(n))) out->defines.push_back({name, *q});
        }
    }
    for (size_t at = t.find("__has_include"); at != std::string::npos; at = t.find("__has_include", at + 1)) {
        size_t k = at + 13; while (k < t.size() && (space(t[k]) || t[k] == '(')) ++k;
        if (auto q = quoted(std::string_view(t.data() + k, std::min<size_t>(t.size() - k, 300)))) out->includes.push_back(*q);
    }
    std::lock_guard l(m);
    infos[key] = out; paths[out->hash] = p;
    return out;
}
// The names in a folder. Windows changes a folder's time whenever a name in it comes or goes, so asking for that is enough.
Files::FolderPtr Files::folder(const std::string& p) {
    auto key = lower(p);
    uint64_t size; int64_t time = 0; bool dir = false;
    bool there = stamp(p, size, time, &dir) && dir;
    { std::lock_guard l(m); auto it = folders.find(key); if (it != folders.end() && it->second->there == there && it->second->time == time) return it->second; }
    auto out = std::make_shared<Folder>(); out->there = there; out->time = time;
    if (there) {
        WIN32_FIND_DATAW d; HANDLE h = FindFirstFileExW(wide(p + "\\*").c_str(), FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h != INVALID_HANDLE_VALUE) { do out->names.insert(lower(utf8(std::wstring(d.cFileName)))); while (FindNextFileW(h, &d)); FindClose(h); }
    }
    std::lock_guard l(m); folders[key] = out; return out;
}
void Files::collect(Plan& p) {
    std::vector<std::string> dirs; std::vector<std::string> forced;
    for (size_t i = 0; i + 1 < p.pre.size(); ++i) {
        if (p.pre[i + 1].empty() || p.pre[i + 1][0] != Mark) continue;
        auto d = p.pre[i + 1].substr(1);
        if (p.pre[i] == "/FI") forced.push_back(d); else dirs.push_back(clean(p.cwd, d));
        ++i;
    }
    for (auto* l : {&p.system, &p.external}) for (auto& d : *l) dirs.push_back(clean(p.cwd, d));
    std::unordered_map<std::string, FolderPtr> seenFolders;    // each folder is asked once for one compile
    auto there = [&](const std::string& full) {
        auto dir = parent(full); auto key = lower(dir);
        auto it = seenFolders.find(key); if (it == seenFolders.end()) it = seenFolders.emplace(key, folder(dir)).first;
        return it->second->names.contains(lower(leaf(full)));
    };
    std::unordered_set<std::string> seen; std::vector<std::string> list;
    auto add = [&](const std::string& f) { if (seen.insert(lower(f)).second) list.push_back(f); };
    std::vector<std::string> open;                             // folders of files with quoted includes: MSVC looks there too
    std::unordered_set<std::string> opened;
    std::vector<std::pair<std::string, std::string>> missed;   // quoted names not found beside their file yet
    auto look = [&](const Include& i, const std::string& from) {
        if (full(back(i.name))) { add(clean("", i.name)); return; }
        if (i.name.find_first_of("*?|<>") != std::string::npos) return;
        if (i.kind == '"' && !from.empty()) {
            auto f = clean(from, i.name); if (there(f)) { add(f); return; }
            missed.push_back({i.name, from});
        }
        for (auto& d : dirs) { auto f = clean(d, i.name); if (there(f)) { add(f); return; } }
    };
    std::unordered_map<std::string, std::vector<Include>> macros; std::set<std::string> asked;
    for (auto& a : p.pre) if (a.starts_with("/D")) {
        auto at = a.find('='); if (at == std::string::npos || at + 2 >= a.size()) continue;
        char c = a[at + 1]; auto end = a.find(c == '<' ? '>' : '"', at + 2);
        if ((c == '<' || c == '"') && end != std::string::npos) macros[a.substr(2, at - 2)].push_back({c, a.substr(at + 2, end - at - 2)});
    }
    add(p.source);
    for (auto& f : forced) look({'"', f}, p.cwd);
    std::vector<std::pair<std::string, std::string>> waiting;  // macro and the folder it was used in
    for (size_t k = 0, m0 = 0;;) {
        for (; k < list.size(); ++k) {
            auto f = list[k]; auto i = info(f);
            if (!i) { if (k == 0) throw Local("its source can't be read"); continue; }
            if (list.size() > 20000) throw Local("it includes too many files");
            p.files.push_back({f, i->hash});
            auto dir = parent(f);
            if (opened.insert(lower(dir)).second) open.push_back(dir);
            for (auto& d : i->defines) { macros[d.first].push_back(d.second); if (asked.contains(d.first)) for (auto& w : waiting) if (w.first == d.first) look(d.second, w.second); }
            for (auto& inc : i->includes) {
                if (inc.kind != 'm') { look(inc, dir); continue; }
                asked.insert(inc.name); waiting.push_back({inc.name, dir});
                if (auto it = macros.find(inc.name); it != macros.end()) for (auto x : it->second) look(x, dir);
            }
        }
        // A quoted name is also looked for beside every file that is open above it. Which ones those are depends on the
        // way there, so all folders seen so far are tried.
        for (; m0 < missed.size(); ++m0) for (size_t d = 0; d < open.size(); ++d) { auto f = clean(open[d], missed[m0].first); if (there(f)) add(f); }
        if (k == list.size()) break;
    }
}
Hash Files::hash(const std::string& p) { auto i = info(p); return i ? i->hash : Hash(); }
std::string Files::pathOf(const Hash& h) { std::lock_guard l(m); auto it = paths.find(h); return it == paths.end() ? "" : it->second; }
void Files::remember(const Hash& h, const std::string& p) { std::lock_guard l(m); paths[h] = p; }

// ---- the compiler ----
json Toolchain::wire() const {
    json list = json::array(); for (auto& f : files) list.push_back({f.name, hex(f.hash), f.size});
    return {{"id", id}, {"version", version}, {"files", list}};
}
std::shared_ptr<const Toolchain> toolchain(const std::string& compiler, Files& files) {
    static std::mutex m; static std::map<std::string, std::pair<int64_t, std::shared_ptr<const Toolchain>>> all;
    uint64_t size; int64_t time; auto key = lower(compiler);
    if (lower(leaf(compiler)) != "cl.exe" || !stamp(compiler, size, time)) throw Local("a compiler Build Helper doesn't know yet: " + leaf(compiler));
    std::lock_guard l(m);
    if (auto it = all.find(key); it != all.end() && it->second.first == time) return it->second.second;
    auto t = std::make_shared<Toolchain>(); t->folder = parent(compiler);
    std::error_code ec;
    for (auto& e : fs::directory_iterator(path(t->folder), ec)) {
        auto n = utf8(e.path().filename());
        if (e.is_directory() && n.size() == 4 && n != "1033" && std::all_of(n.begin(), n.end(), [](char c) { return isdigit((unsigned char)c); })) throw Local("this compiler has messages in other languages");
    }
    std::string all_;
    // The four programs, what they load from their own folder, and what they only ask for by name while they run.
    std::set<std::string> names;
    for (auto* n : {"cl.exe", "c1.dll", "c1xx.dll", "c2.dll", "1033\\clui.dll"}) {
        uint64_t s; int64_t tm; auto f = t->folder + "\\" + n; if (!stamp(f, s, tm)) throw Local(std::string("the compiler's folder has no ") + n);
        names.insert(n); std::set<std::wstring> more; imports(path(f), more); for (auto& x : more) names.insert(utf8(x));
    }
    for (auto* n : {"mspdbcore.dll", "msobj140.dll", "pgodb140.dll", "tbbmalloc.dll", "msvcp140.dll", "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll"}) names.insert(n);
    for (auto& n : names) {
        auto f = t->folder + "\\" + n; uint64_t s; int64_t tm; if (!stamp(f, s, tm)) continue;
        auto h = files.hash(f); t->files.push_back({n, h, s}); all_ += n + h;
    }
    t->id = hex(hashOf(all_)).substr(0, 32);
    DWORD zero, n = GetFileVersionInfoSizeW(wide(compiler).c_str(), &zero); std::string data(n, 0); VS_FIXEDFILEINFO* v = nullptr; UINT len = 0;
    if (n && GetFileVersionInfoW(wide(compiler).c_str(), 0, n, data.data()) && VerQueryValueW(data.data(), L"\\", (void**)&v, &len) && v)
        t->version = "MSVC " + std::to_string(v->dwFileVersionMS >> 16) + "." + std::to_string(v->dwFileVersionMS & 65535) + "." + std::to_string(v->dwFileVersionLS >> 16);
    else t->version = "MSVC";
    all[key] = {time, t}; return t;
}
std::string mathPrint() {
    static const std::string print = [] {
        auto lib = LoadLibraryExW(L"ucrtbase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib) return std::string();
        std::vector<double> v{0.0, -0.0, 0.5, 1.0, -1.0, 2.0, 1e-300, 1e300, 0.7311, 3.141592653589793};
        uint64_t x = 0x9E3779B97F4A7C15; const double range[] = {1, 1, 10, 700, 1e6};
        while (v.size() < 1500) { x = x * 6364136223846793005ull + 1442695040888963407ull; double u = double(x >> 11) / 9007199254740992.0; v.push_back((u * 2 - 1) * range[v.size() % 5]); }
        std::string all; auto add = [&](double r) { if (r != r) r = 0.123456; all.append((const char*)&r, 8); };
        for (auto* n : {"asin", "acos", "atan", "cos", "cosh", "exp", "log", "log2", "log10", "sin", "sinh", "sqrt", "tan", "tanh"}) if (auto f = (double (*)(double))GetProcAddress(lib, n)) for (double d : v) add(f(d));
        for (auto* n : {"pow", "fmod", "atan2"}) if (auto f = (double (*)(double, double))GetProcAddress(lib, n)) for (size_t i = 0; i + 7 < v.size(); ++i) add(f(std::abs(v[i]), v[i + 7]));
        return hex(hashOf(all)).substr(0, 16);
    }();
    return print;
}

// ---- on the helper ----
std::string underRoot(const std::string& root, const std::string& p) { return full(p) ? root + p.substr(0, 1) + p.substr(2) : p; }
void putBack(std::string& text, const std::string& root) {
    // root is ...\<token>\ and the token is random, so it stands nowhere else. Three ways to write it: as it is, in a
    // string literal, and with slashes.
    std::string twice, slash = root;
    for (char c : root) { twice += c; if (c == '\\') twice += c; }
    for (auto& c : slash) if (c == '\\') c = '/';
    auto same = [](char a, char b) { return tolower((unsigned char)a) == tolower((unsigned char)b); };
    std::string out; out.reserve(text.size());
    auto low = lower(root); auto token = low.substr(low.find_last_of('\\', low.size() - 2) + 1); token.pop_back();
    size_t from = 0;
    for (size_t at = 0;;) {
        auto hit = std::search(text.begin() + at, text.end(), std::boyer_moore_horspool_searcher(token.begin(), token.end(), [](char c) { return std::hash<int>()(tolower((unsigned char)c)); }, same));
        if (hit == text.end()) break;
        size_t t = size_t(hit - text.begin()); at = t + token.size();
        for (const std::string* form : std::initializer_list<const std::string*>{&twice, &root, &slash}) {
            size_t tail = form == &twice ? 2 : 1, head = form->size() - tail - token.size();
            if (t < from + head || t + token.size() + tail >= text.size() || !std::equal(form->begin(), form->end(), text.begin() + (t - head), same)) continue;
            out.append(text, from, t - head - from);
            from = t + token.size() + tail; out += text[from++]; out += ':'; at = from; break;
        }
    }
    out.append(text, from, std::string::npos); text = std::move(out);
}
Compiled compile(const Sandbox& box, const json& plan, const fs::path& tool, const fs::path& root8, const fs::path& work, bool gentle, const std::atomic<bool>* stop) {
    Compiled done; auto root = utf8(root8);
    auto map = [&](std::string s) {                            // a path in an option, written the way it was
        if (!full(s)) return s;
        auto r = root; if (s[2] == '/') for (auto& c : r) if (c == '\\') c = '/';
        return r + s.substr(0, 1) + s.substr(2);
    };
    Sandbox::Run r; r.program = tool / "cl.exe"; r.temp = work; r.gentle = gentle; r.stop = stop;
    r.env = {{"VSLANG", "1033"}};
    std::string include; for (auto& d : plan.at("system")) include += map(d) + ";";
    std::string external; for (auto& d : plan.at("external")) external += map(d) + ";";
    r.env.push_back({"INCLUDE", include});
    if (!external.empty()) r.env.push_back({"EXTERNAL_INCLUDE", external});
    r.folder = path(underRoot(root, plan.at("cwd")));
    std::error_code ec; fs::create_directories(r.folder, ec);
    auto text = work / "source.i"; auto object = work / "out.obj";
    r.args = {"/nologo", "/showIncludes", "/P", "/Fi" + utf8(text), plan.at("cpp").get<bool>() ? "/TP" : "/TC"};
    auto& pre = plan.at("pre");
    for (size_t i = 0; i < pre.size(); ++i) { auto a = pre[i].get<std::string>(); if (i + 1 < pre.size() && pre[i + 1].get<std::string>().starts_with(Mark)) r.args.push_back(a + map(pre[++i].get<std::string>().substr(1))); else r.args.push_back(a); }
    for (auto& a : plan.at("gen")) r.args.push_back(a);
    auto source = plan.at("source").get<std::string>();
    r.args.push_back(map(source));
    auto begun = Clock::now();
    auto a = box.run(r);
    if (a.stopped || a.late) { done.why = a.late ? "it took too long" : "stopped"; return done; }
    // Anything the compiler has to say, it says at home, where it can be read and acted on.
    std::string notes, said;
    auto name = leaf(source);
    for (auto* s : {&a.out, &a.err}) for (size_t at = 0; at < s->size();) {
        auto end = std::min(s->find('\n', at), s->size() - 1) + 1; auto line = s->substr(at, end - at); at = end;
        if (line.starts_with("Note: including file:")) notes += line;
        else { while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back(); if (!line.empty() && line != name && said.empty()) said = line; }
    }
    if (a.code || !said.empty()) { putBack(said, root); done.why = "a message: " + said.substr(0, 300); return done; }
    done.first = a.wall; done.cpu = a.cpu;
    auto t = slurpInside(work, text); if (!t) { done.why = "no preprocessed text"; return done; }
    putBack(*t, root); putBack(notes, root);
    spill(text, *t);
    Sandbox::Run c = r; c.folder = work; c.env = {{"VSLANG", "1033"}};
    c.args = {"/nologo", plan.at("cpp").get<bool>() ? "/TP" : "/TC", "/c", "/cgthreads1", "/Fo" + utf8(object)};
    for (auto& g : plan.at("gen")) c.args.push_back(g);
    c.args.push_back(utf8(text));
    auto b = box.run(c);
    done.seconds = seconds(Clock::now() - begun); done.cpu += b.cpu;
    if (b.stopped || b.late) { done.why = b.late ? "it took too long" : "stopped"; return done; }
    auto trim = [](std::string s) { while (!s.empty() && s.back() <= ' ') s.pop_back(); return s; };
    // Errors are said at home, where the source can be changed under them. Warnings come back as they are: the text says
    // which file and line it came from, so they read the same.
    if (b.code || !trim(b.err).empty() || !b.out.starts_with("source.i")) {
        auto said = trim(b.out).size() > 8 ? trim(b.out).substr(8) : trim(b.err); while (!said.empty() && said[0] <= ' ') said.erase(0, 1);
        done.why = "a message: " + said.substr(0, 300); return done;
    }
    auto warnings = b.out.substr(8); if (warnings.starts_with("\r\n")) warnings.erase(0, 2);
    auto o = slurpInside(work, object); if (!o || o->empty()) { done.why = "no object"; return done; }
    done.object = std::move(*o); done.out = name + "\r\n" + (plan.at("notes").get<bool>() ? notes : "") + warnings; done.ok = true;
    return done;
}
}
