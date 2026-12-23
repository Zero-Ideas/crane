#pragma once
// Runs one program from somebody else's computer in a Windows AppContainer: it reaches no network, none of the user's files
// and no other program. It can read the folders given to the box and write only in its own work folder. Everything it
// starts ends with it.
#include "util.hpp"

namespace bh {
class Sandbox {
public:
    explicit Sandbox(const std::wstring& name);   // throws when Windows can't make one: then this computer doesn't help
    ~Sandbox();
    Sandbox(const Sandbox&) = delete;
    // Lets programs in the box read (or also write) a folder and all that is made in it from now on.
    void allow(const fs::path& folder, bool write) const;
    struct Run {
        fs::path program, folder;                              // the folder it starts in
        std::vector<std::string> args;
        std::vector<std::pair<std::string, std::string>> env;  // beside the few variables every program needs
        fs::path temp;
        double limit = 900;                                    // seconds
        uint64_t memory = 0;                                   // bytes for it and its children together, 0: no limit
        bool gentle = true;                                    // below normal priority
        const std::atomic<bool>* stop = nullptr;
    };
    struct Result { uint32_t code = 0; std::string out, err; bool late = false, stopped = false; double wall = 0, cpu = 0; };
    Result run(const Run& r) const;                            // throws when it can't be started
private:
    PSID sid = nullptr;
};
// Reads a file a program in the box wrote. Nothing when it lies outside `folder`: it may have put a link there.
std::optional<std::string> slurpInside(const fs::path& folder, const fs::path& file);
std::string quote(const std::string& arg);                     // for a Windows command line
}
