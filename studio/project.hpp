#pragma once
// Projects made in the Studio form: the same signed releases as a hand-written manifest, from plain settings. Crane
// writes the manifest, packs the folder, keeps one repository and its keys, and counts branch revisions itself.
#include "studio.hpp"

namespace crane::studio {

// Settings, as the form saves them:
//   {id, name, publisher, version, kind: "portable"|"archive", folder, branch, license, notes, summary, about, accent,
//    documentation, support, highlights: [text],
//    shortcuts: ["desktop", "applications"], profiles: [{label, args}], builds: [{os, arch, source, entry}]}
std::string slugOf(const std::string& text);                     // "My Game 2" -> "my-game-2". Empty when nothing usable is left
std::vector<std::string> splitArguments(const std::string& line);   // spaces separate, double quotes group
std::string projectManifest(const json& spec);                   // the manifest text. Throws with a sentence for the person
std::string nextVersion(const std::string& version);             // 1.2.3 -> 1.2.4

// Files that could start the application, best guess first. Relative paths with forward slashes.
std::vector<std::string> programsIn(const fs::path& folder, const std::string& os, size_t limit = 200);
// Packs a folder, keeping its structure, or one file, of any size, a piece at a time. No links.
// Sizes and positions from `big` on are written as zip64. Tests lower it.
void packZip(const fs::path& source, const fs::path& zip, uint64_t big = 0xF0000000u);

struct Published { std::string version, branch; int64_t revision = 0; fs::path repository, root; };
// Packs, builds, test-installs when a build fits this computer, then signs and publishes. Uses <home>/repository and
// <home>/keys, creating both the first time. Nothing is published when any step fails.
Published publishProject(const json& spec, const fs::path& home, int64_t now);
}
