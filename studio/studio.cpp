#include "studio.hpp"
#include "archive.hpp"
#include "store.hpp"
#include <algorithm>
#include <fstream>
#include <sodium.h>

namespace crane::studio {
using packages::Invalid;
using tuf::Err;

namespace {
std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) throw tuf::Error(Err::Storage, "cannot read " + p.string());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
std::string baseName(const std::string& p) { auto s = p.rfind('/'); return s == std::string::npos ? p : p.substr(s + 1); }
const char* actionFor(const std::string& code) {
    static const std::map<std::string, const char*> table = {
        {"SCHEMA", "Correct the field named in the message."}, {"ARCH", "universal builds exist only on macOS. Use x64 or arm64."},
        {"LIBC", "Give libc and min_libc on Linux builds, and on no others."}, {"DUPLICATE_TARGET", "Each OS, CPU, libc and component may have one build."},
        {"MISSING_TARGET", "Every selected component needs a build for each base target."}, {"NO_ENTRY", "Name the file that starts the app."},
        {"UNEXPECTED_ENTRY", "Remove the entry. Only portable and declarative packages start from one."}, {"DEFAULT_PROFILE", "Pick the id of a launch profile you defined."},
        {"DUPLICATE_PROFILE", "Launch profile ids must be unique."}, {"UNSUPPORTED_EXTENSION", "This required extension is not supported. Use a compatible client or remove the extension if the package does not need it."},
        {"MISSING_BUILD", "Build this platform and place the file in the dist folder."}, {"COMPONENT", "Name a component that is declared."},
        {"REQUIRED_COMPONENT", "A required component must also be selected."}, {"SHORTCUT", "Only launchable packages may ask for shortcuts."},
        {"HOST", "Only add-ons name a host, and it must be a declared dependency."}, {"MANIFEST_SIZE", "Shorten the manifest below 256 KiB."}};
    auto it = table.find(code);
    return it == table.end() ? "See the message for details." : it->second;
}
Diagnostic diag(const Invalid& e) {
    std::string detail = e.what();
    auto sp = detail.find(' ');
    detail = sp == std::string::npos ? "" : detail.substr(sp + 1);
    auto isField = detail.find(' ');
    return {e.code, isField == std::string::npos ? "" : detail.substr(0, isField), detail.empty() ? e.code : detail, actionFor(e.code), false};
}
std::string digestOf(json lock) { lock.erase("digest"); return tuf::sha256Hex(tuf::canonical(tuf::parse(lock.dump()))); }
release::Artifact toRelease(const packages::Artifact& a) { return {a.os, a.arch, a.minOs, a.libc, a.minLibc, baseName(a.file), a.entry, a.component}; }
}

json toJson(const Diagnostic& d) { return {{"code", d.code}, {"field", d.field}, {"message", d.message}, {"action", d.action}, {"retryable", d.retryable}}; }
std::string releasePath(const std::string& p, const std::string& v, const std::string& f) { return p + "/" + v + "/" + f; }
std::string branchPath(const std::string& p, const std::string& b) { return p + "/branches/" + b + ".json"; }

std::vector<Diagnostic> validateProject(const std::string& text) {
    try { validate(packages::parseToml(text)); return {}; }
    catch (const Invalid& e) { return {diag(e)}; }
}

json previewPage(const std::string& text) {
    auto doc = packages::parseToml(text);
    packages::validate(doc);
    auto pkg = packages::read(doc);
    json page = {{"title", doc.get("package")->get("name")->s}, {"version", pkg.version}, {"publisher", pkg.publisher}, {"components", json::array()}, {"requirements", json::array()}, {"unavailable", json::array()}};
    if (auto* p = doc.get("page")) {
        auto text = [&](const char* k) { auto* v = p->get(k); return v ? v->s : std::string(); };
        page["summary"] = text("summary");
        if (!text("about").empty()) page["components"].push_back({{"kind", "text"}, {"title", "About"}, {"value", text("about")}});
        if (auto* h = p->get("highlights")) { json list = json::array(); for (auto& i : h->items) list.push_back(i.s); page["components"].push_back({{"kind", "list"}, {"title", "Highlights"}, {"value", list}}); }
        for (auto* link : {"documentation", "support"}) if (!text(link).empty()) page["components"].push_back({{"kind", "link"}, {"title", link}, {"value", text(link)}});
        if (auto* b = p->get("blocks")) for (auto& i : b->items) page["components"].push_back({{"kind", i.get("kind")->s == "image" ? "image" : "text"}, {"title", i.get("title")->s}, {"value", i.get("value")->s}});
        page["accent"] = text("accent").empty() ? "lagoon" : text("accent");
    } else page["summary"] = "";
    for (auto& a : pkg.artifacts) {
        std::string line = a.os + " " + a.arch + (a.minOs.empty() ? "" : " from " + a.minOs) + (a.libc.empty() ? "" : " " + a.libc + " " + a.minLibc + "+");
        page["requirements"].push_back(line);
    }
    return page;
}

std::string buildRelease(const std::string& text, const fs::path& dist, size_t chunk) {
    packages::Node doc;
    try { doc = packages::parseToml(text); packages::validate(doc); }
    catch (const Invalid& e) { throw BuildFailure({diag(e)}); }
    auto pkg = packages::read(doc);
    std::vector<Diagnostic> missing;
    for (auto& a : pkg.artifacts)
        if (!fs::exists(dist / baseName(a.file)))
            missing.push_back({"MISSING_BUILD", "artifact " + a.os + "/" + a.arch, "No build for " + a.os + " " + a.arch + " at " + (dist / baseName(a.file)).string(), actionFor("MISSING_BUILD"), false});
    if (!missing.empty()) throw BuildFailure(missing);

    json artifacts = json::array();
    for (auto& a : pkg.artifacts) {
        auto file = dist / baseName(a.file);
        // Read in pieces: a build can be larger than memory. Bigger ones get bigger pieces, so the signed list of hashes stays small.
        uint64_t size = fs::file_size(file);
        size_t piece = chunk; while (size / piece > 1024 && piece < (16u << 20)) piece *= 2;
        json sums = json::array();
        {
            std::ifstream in(file, std::ios::binary);
            std::string buf;
            for (uint64_t at = 0; at < size; at += buf.size()) {
                buf.resize((size_t)std::min<uint64_t>(piece, size - at));
                if (!in.read(buf.data(), (std::streamsize)buf.size())) throw tuf::Error(Err::Storage, "cannot read " + file.string());
                sums.push_back(tuf::sha256Hex(buf));
            }
        }
        auto whole = release::sha256OfFile(file);
        json inventory = json::array();
        auto fmt = packages::formatOf(file.filename().string());
        if (fmt == packages::Format::Single) {
            auto entry = !a.entry.empty() ? a.entry : !pkg.entry.empty() ? pkg.entry : file.filename().string();
            inventory.push_back({{"path", entry}, {"size", size}, {"sha256", whole}});
        } else {
            packages::ExtractLimits look; look.write = false;      // the same reader an install uses, without filling the disk
            try { for (auto& e : packages::extract(file, fmt, fs::temp_directory_path() / "crane-build-unused", look)) if (!e.directory) inventory.push_back({{"path", e.path}, {"size", e.size}, {"sha256", e.sha256}}); }
            catch (const tuf::Error& e) { throw BuildFailure({{"UNSAFE_ARCHIVE", "artifact " + a.os + "/" + a.arch, e.what(), "Rebuild the archive without links, special files or unsafe paths.", false}}); }
        }
        std::sort(inventory.begin(), inventory.end(), [](const json& x, const json& y) { return x["path"] < y["path"]; });
        json art = {{"os", a.os}, {"arch", a.arch}, {"file", baseName(a.file)}, {"sha256", whole}, {"size", size},
                    {"chunks", {{"size", piece}, {"sha256", sums}}}, {"inventory", inventory}};
        for (auto [k, v] : std::vector<std::pair<const char*, std::string>>{{"min_os", a.minOs}, {"libc", a.libc}, {"min_libc", a.minLibc}, {"entry", a.entry}, {"component", a.component}})
            if (!v.empty()) art[k] = v;
        artifacts.push_back(art);
    }
    json lock = {{"schema", 1}, {"package", {{"id", pkg.id}, {"version", pkg.version}, {"publisher", pkg.publisher}}}, {"branch", pkg.branch},
                 {"install", {{"kind", pkg.kind}, {"entry", pkg.entry}, {"preserve", pkg.preserve}, {"shortcuts", pkg.shortcuts}}}, {"artifacts", artifacts}};
    if (!pkg.folder.empty()) lock["install"]["folder"] = pkg.folder;
    lock["about"] = {{"license", doc.get("package")->get("license")->s}, {"notes", doc.get("release")->get("notes")->s}};
    json launch = json::object();
    if (pkg.launchable) {
        json profiles = json::array();
        for (auto& p : pkg.profiles) profiles.push_back({{"id", p.id}, {"label", p.label}, {"args", p.args}});
        launch = {{"default", pkg.defaultProfile}, {"profiles", profiles}};
    }
    lock["launch"] = launch;
    lock["page"] = previewPage(text);
    if (auto ext = doc.get("extensions")) {
        auto encode = [](auto&& self, const packages::Node& n) -> json {
            if (n.kind == packages::Node::String) return n.s;
            if (n.kind == packages::Node::Int) return n.i;
            if (n.kind == packages::Node::Bool) return n.b;
            if (n.kind == packages::Node::Array) {
                auto a = json::array();
                for (auto& item : n.items) a.push_back(self(self, item));
                return a;
            }
            auto o = json::object();
            for (auto& [k, v] : n.fields) o[k] = self(self, v);
            return o;
        };
        lock["extensions"] = encode(encode, *ext);
    }
    lock["digest"] = digestOf(lock);
    return lock.dump(2);
}
bool lockIsIntact(const json& lock) { return lock.contains("digest") && lock["digest"] == digestOf(lock); }

namespace {
packages::Package packageOf(const json& lock) {
    packages::Package p;
    p.id = lock["package"]["id"]; p.version = lock["package"]["version"]; p.publisher = lock["package"]["publisher"];
    p.kind = lock["install"]["kind"]; p.entry = lock["install"].value("entry", "");
    for (auto& x : lock["install"].value("preserve", json::array())) p.preserve.push_back(x);
    p.branch = lock.value("branch", "");
    return p;
}
packages::Payload payloadOf(const json& art, const fs::path& dist) {
    packages::Payload pl;
    pl.file = dist / art["file"].get<std::string>(); pl.fileName = art["file"]; pl.digest = art["sha256"];
    for (auto& i : art["inventory"]) pl.inventory.push_back({i["path"], i["size"], i["sha256"]});
    pl.entry = art.value("entry", "");
    return pl;
}
}

TestReport testRelease(const std::string& lockText, const fs::path& dist, const release::HostFacts& host, const fs::path& scratch) {
    TestReport r;
    auto lock = json::parse(lockText, nullptr, false);
    if (lock.is_discarded() || !lockIsIntact(lock)) { r.problems.push_back({"LOCK_CHANGED", "digest", "The release lock does not match its digest.", "Rebuild the release.", false}); return r; }
    std::error_code ec;
    fs::remove_all(scratch, ec);
    struct Cleanup { fs::path p; ~Cleanup() { std::error_code e; fs::remove_all(p, e); } } cleanup{scratch};
    try {
        std::vector<release::Artifact> list;
        for (auto& a : lock["artifacts"]) list.push_back({a["os"], a["arch"], a.value("min_os", ""), a.value("libc", ""), a.value("min_libc", ""), a["file"], a.value("entry", ""), a.value("component", "")});
        auto pick = release::selectTarget(host, list);
        r.steps.push_back("selected " + list[pick.index].file);
        auto& art = lock["artifacts"][pick.index];
        auto pkg = packageOf(lock);
        auto payload = payloadOf(art, dist);
        if (payload.entry.empty()) payload.entry = pkg.entry;
        packages::PackageStore store(scratch / "packages");
        packages::PackageId id{pkg.publisher, pkg.id, pkg.branch.empty() ? "test" : pkg.branch};
        store.install(id, pkg, payload); r.steps.push_back("installed in a disposable profile");
        store.verify(id); r.steps.push_back("verified against the receipt");
        auto receipt = store.receipt(id);
        if (!receipt->files.empty()) {                                                                // damage something and repair it
            auto victim = store.versionDir(id, pkg.version) / fs::u8path(receipt->files.begin()->first);
            { std::ofstream(victim, std::ios::binary | std::ios::trunc) << "damaged"; }
            store.repair(id, pkg, payload); store.verify(id); r.steps.push_back("repaired a damaged file");
        }
        store.uninstall(id); r.steps.push_back("uninstalled");
        r.ok = true;
    } catch (const release::SelectException& e) { r.problems.push_back({release::name(e.code), "host", e.what(), "Build a version for this platform.", false}); }
    catch (const tuf::Error& e) { r.problems.push_back({tuf::name(e.code), "", e.what(), "Fix the build and try again.", false}); }
    return r;
}

namespace {
int64_t revisionOf(release::Author& a, const std::string& path, std::string* bytes = nullptr) {
    if (!a.get(path)) return 0;
    auto text = slurp(a.targets() / fs::path(path));
    if (bytes) *bytes = text;
    auto doc = json::parse(text, nullptr, false);
    return doc.is_object() ? doc.value("revision", 0) : 0;
}
PublishResult point(release::Author& a, const std::string& package, const std::string& branch, const std::string& version, const std::string& digest, int64_t expected, const std::string& withdrawn = {}) {
    auto path = branchPath(package, branch);
    std::string previous;
    auto rev = revisionOf(a, path, &previous);
    if (rev != expected) throw PublishFailure("STALE_BRANCH", "the branch is at revision " + std::to_string(rev) + ", not " + std::to_string(expected));
    json p = {{"revision", rev + 1}, {"version", version}, {"release", digest}, {"previous", previous.empty() ? "" : tuf::sha256Hex(previous)}};
    if (!withdrawn.empty()) p["withdrawn"] = withdrawn;
    a.put(path, p.dump());
    return {rev + 1, digest};
}
}

int64_t branchRevision(release::Author& author, const std::string& package, const std::string& branch) { return revisionOf(author, branchPath(package, branch)); }

PublishResult publish(release::Author& author, const std::string& lockText, const fs::path& dist, int64_t expected, bool take) {
    auto lock = json::parse(lockText, nullptr, false);
    if (lock.is_discarded() || !lockIsIntact(lock)) throw PublishFailure("LOCK_CHANGED", "the release lock does not match its digest. Rebuild it");
    std::string package = lock["package"]["id"], version = lock["package"]["version"], branch = lock["branch"], digest = lock["digest"];
    auto lockPath = releasePath(package, version, "lock.json");
    if (auto existing = author.get(lockPath)) {
        if (existing->sha256 != tuf::sha256Hex(lockText)) throw PublishFailure("VERSION_EXISTS", version + " is already published with different content");
    }
    // Check the branch before anything is written, so a lost race changes nothing.
    auto bpath = branchPath(package, branch);
    if (revisionOf(author, bpath) != expected) throw PublishFailure("STALE_BRANCH", "the branch moved. Read its current revision and try again");
    json manifestArtifacts = json::array();
    for (auto& a : lock["artifacts"]) {
        json custom = {{"chunks", a["chunks"]}, {"inventory", a["inventory"]}};
        try { author.putFile(releasePath(package, version, a["file"]), dist / a["file"].get<std::string>(), a["sha256"], custom.dump(), take); }
        catch (const tuf::Error& e) {
            if (e.code != Err::LengthOrHash) throw;
            throw PublishFailure("BUILD_CHANGED", a["file"].get<std::string>() + " changed since the release was built");
        }
        json m = {{"os", a["os"]}, {"arch", a["arch"]}, {"file", a["file"]}};
        for (auto* k : {"min_os", "libc", "min_libc", "entry", "component"}) if (a.contains(k)) m[k] = a[k];
        manifestArtifacts.push_back(m);
    }
    author.put(releasePath(package, version, "manifest.json"), json{{"schema", 1}, {"package", package}, {"version", version}, {"artifacts", manifestArtifacts}}.dump());
    author.put(lockPath, lockText);
    auto result = point(author, package, branch, version, digest, expected);     // the branch pointer is the last write before the signed generation
    author.commit();
    return result;
}

PublishResult promote(release::Author& author, const std::string& package, const std::string& branch, const std::string& version, int64_t expected) {
    auto lockPath = releasePath(package, version, "lock.json");
    if (!author.get(lockPath)) throw PublishFailure("NO_SUCH_RELEASE", version + " has not been published");
    if (author.get(releasePath(package, version, "revoked.json"))) throw PublishFailure("REVOKED", version + " was withdrawn");
    auto lock = json::parse(slurp(author.targets() / fs::path(lockPath)));
    auto result = point(author, package, branch, version, lock["digest"], expected);
    author.commit();
    return result;
}

void withdraw(release::Author& author, const std::string& package, const std::string& version) {
    auto lockPath = releasePath(package, version, "lock.json");
    if (!author.get(lockPath)) throw PublishFailure("NO_SUCH_RELEASE", version + " has not been published");
    auto lock = json::parse(slurp(author.targets() / fs::path(lockPath)));
    json digests = json::array();
    for (auto& a : lock["artifacts"]) digests.push_back(a["sha256"]);
    author.put(releasePath(package, version, "revoked.json"), json{{"sha256", digests}}.dump());
    for (auto& path : author.paths()) {
        if (path.rfind(package + "/branches/", 0) != 0) continue;
        std::string bytes;
        auto rev = revisionOf(author, path, &bytes);
        auto doc = json::parse(bytes, nullptr, false);
        if (doc.is_object() && doc.value("version", "") == version) {
            auto branch = path.substr(package.size() + 10, path.size() - package.size() - 10 - 5);
            point(author, package, branch, "", "", rev, version);
        }
    }
    author.commit();
}
}
