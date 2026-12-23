#pragma once
// An update downloads a whole Crane, but the launcher that was installed stays the one that starts it. So Crane, started
// from a downloaded set (launcher/releases.hpp), puts that set's launcher in the place of an older installed one.
#include "host.hpp"
#include "json.hpp"
#include <filesystem>
#include <fstream>
#include <array>
#include <cstdio>

namespace crane {
// "1.2.3" as numbers. Anything else, a preview for example, is left alone.
inline bool threeNumbers(const std::string& v,std::array<int,3>& n){char rest;return std::sscanf(v.c_str(),"%d.%d.%d%c",&n[0],&n[1],&n[2],&rest)==3;}
// `own` is the folder Crane runs from, `launcher` the launcher that started it. Returns whether it was replaced.
// Any problem leaves the old launcher as it was: it still works.
inline bool renewLauncher(const std::filesystem::path& own,const std::filesystem::path& launcher)noexcept try{
    namespace fs=std::filesystem;
    std::error_code e;
    auto old=launcher;old+=".old";
    if(fs::exists(launcher,e))fs::remove(old,e);                     // left by the last time, when it was still running
    if(own.empty()||!fs::is_regular_file(launcher,e)||!fs::exists(own/"complete",e))return false;   // only from a verified download
    auto manifest=[](const fs::path& p){std::ifstream in(p,std::ios::binary);return nlohmann::json::parse(in,nullptr,false);};
    auto mine=manifest(own/"release.json");
    if(!mine.is_object())return false;
    // What was installed says how old the launcher is. Without that it isn't an installation: hands off.
    auto theirs=manifest(launcher.parent_path()/"releases"/mine.value("os","")/mine.value("arch","")/"release.json");
    std::array<int,3> was{},is{};
    if(!theirs.is_object()||!threeNumbers(theirs.value("version",""),was)||!threeNumbers(mine.value("version",""),is)||was>=is)return false;
    auto name=launcher.filename().string();
    auto files=mine.value("files",nlohmann::json::object());
    if(!files.contains(name))return false;
    auto sha=files[name].value("sha256","");
    if(modules::sha256File(launcher)==sha)return false;              // done before
    auto next=launcher;next+=".new";
    fs::copy_file(own/name,next,fs::copy_options::overwrite_existing);
    if(modules::sha256File(next)!=sha){fs::remove(next,e);return false;}
#ifndef _WIN32
    fs::permissions(next,fs::perms::owner_exec,fs::perm_options::add,e);
#endif
    fs::rename(launcher,old,e);                                      // Windows allows this for a running program
    if(e){fs::remove(next,e);return false;}
    fs::rename(next,launcher,e);
    if(e){std::error_code back;fs::rename(old,launcher,back);fs::remove(next,back);return false;}
    fs::remove(old,e);
    return true;
}catch(...){return false;}
}
