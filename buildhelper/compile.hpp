#pragma once
// One compile as it travels: what the command says, which files it can read, and how it is done again on another computer.
//
// The helper gets the same tree of files under a folder of its own (`root` + "C\Users\.."), so includes find each other the
// way they do at home. It preprocesses there, puts the real paths back into the text, and compiles that text. The text is
// the same, byte for byte, as preprocessing at home gives, so __FILE__, line numbers and the list of includes are too.
//
// Whatever can't be done exactly (a program database, precompiled headers, an unknown option) is not sent: `Local` says why.
#include "sandbox.hpp"

namespace bh {
struct Local : std::runtime_error { using std::runtime_error::runtime_error; };   // this one is compiled at home

struct Request {                                               // what the launcher was called with
    std::vector<std::string> args;                             // args[0] is the compiler
    std::string cwd;
    std::map<std::string, std::string> env;                    // only the variables the compiler reads
};
struct Entry { std::string path; Hash hash; };                 // a file by its full path at home
struct Plan {
    std::string compiler, cwd, source, object;                 // full paths
    std::string sourceArg;                                     // the source as the command wrote it
    bool cpp = true, notes = false;                            // notes: it wants the list of includes
    std::vector<std::string> pre, gen;                         // options for the preprocessor, and for both steps. Paths have \x01 in front
    std::vector<std::string> system, external;                 // the folders in INCLUDE and EXTERNAL_INCLUDE
    std::vector<Entry> files;
    std::string name;                                          // of the object: what its source is called on the helper
    json wire() const;                                         // all of it but the files
};
Plan readCommand(const Request& r);                            // throws Local

// What is known about the files at home. Asked by many threads.
class Files {
public:
    void collect(Plan& p);                                     // fills p.files with everything the source can include
    Hash hash(const std::string& path);                        // empty when there is no such file
    std::string pathOf(const Hash& h);                         // a file that had this content, or empty
    void remember(const Hash& h, const std::string& path);
private:
    struct Include { char kind; std::string name; };           // '"', '<', or 'm' for a macro
    struct Info { uint64_t size = 0; int64_t time = 0; Hash hash; std::vector<Include> includes; std::vector<std::pair<std::string, Include>> defines; };
    struct Folder { int64_t time = 0; bool there = false; std::unordered_set<std::string> names; };
    using InfoPtr = std::shared_ptr<const Info>;
    using FolderPtr = std::shared_ptr<const Folder>;
    InfoPtr info(const std::string& path);
    FolderPtr folder(const std::string& path);
    std::mutex m;
    std::unordered_map<std::string, InfoPtr> infos;
    std::unordered_map<std::string, FolderPtr> folders;
    std::unordered_map<Hash, std::string> paths;
};

// The compiler itself: the files a helper needs to run it, by content.
struct Toolchain {
    std::string id, version, folder;                           // id: a hash of the list below
    struct File { std::string name; Hash hash; uint64_t size; };
    std::vector<File> files;
    json wire() const;
};
std::shared_ptr<const Toolchain> toolchain(const std::string& compiler, Files& files);   // throws Local when it isn't one we know
std::string mathPrint();   // of what this Windows answers for sin, pow, ..: the compiler works out constants with them

struct Compiled { bool ok = false; std::string why, out, object; double seconds = 0, first = 0, cpu = 0; };   // first: the preprocessor's part
// On the helper. `root` ends with a backslash and holds the files; `work` is this job's own empty folder.
Compiled compile(const Sandbox& box, const json& plan, const fs::path& tool, const fs::path& root, const fs::path& work, bool gentle, const std::atomic<bool>* stop);
std::string underRoot(const std::string& root, const std::string& path);   // where a file from home lies there
void putBack(std::string& text, const std::string& root);      // real paths instead of the ones under root
}
