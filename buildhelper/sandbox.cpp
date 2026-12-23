#include "sandbox.hpp"
#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>

namespace bh {
std::string quote(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) return a;
    std::string out = "\""; size_t slashes = 0;
    for (char c : a) {
        if (c == '\\') { ++slashes; continue; }
        if (c == '"') out.append(slashes * 2 + 1, '\\'); else out.append(slashes, '\\');
        slashes = 0; out += c;
    }
    out.append(slashes * 2, '\\'); return out + "\"";
}
std::optional<std::string> slurpInside(const fs::path& folder, const fs::path& file) {
    auto real = [](const fs::path& p) {
        Handle f(CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        std::wstring s(32768, 0); s.resize(f ? GetFinalPathNameByHandleW(f.h, s.data(), 32768, 0) : 0); return s;
    };
    auto base = real(folder), at = real(file);                 // the program has ended, so it can't change its mind in between
    if (base.empty() || !at.starts_with(base + L"\\")) return {};
    return slurp(file);
}
Sandbox::Sandbox(const std::wstring& name) {
    auto r = CreateAppContainerProfile(name.c_str(), L"Build Helper", L"Runs compile jobs for Build Helper", nullptr, 0, &sid);
    if (FAILED(r)) r = DeriveAppContainerSidFromAppContainerName(name.c_str(), &sid);
    need(SUCCEEDED(r) && sid, "Windows can't run programs in a locked box on this computer (" + std::to_string((unsigned)r) + ")");
}
Sandbox::~Sandbox() { if (sid) FreeSid(sid); }
void Sandbox::allow(const fs::path& folder, bool write) const {
    PACL old = nullptr, fresh = nullptr; PSECURITY_DESCRIPTOR sd = nullptr;
    auto name = folder.wstring();
    DWORD e = GetNamedSecurityInfoW(name.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old, nullptr, &sd);
    need(!e, "Cannot read who may use " + utf8(folder.filename()) + ": " + systemError(e));
    EXPLICIT_ACCESSW a{};
    a.grfAccessPermissions = write ? GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | DELETE | FILE_DELETE_CHILD : GENERIC_READ | GENERIC_EXECUTE;
    a.grfAccessMode = SET_ACCESS; a.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    a.Trustee.TrusteeForm = TRUSTEE_IS_SID; a.Trustee.TrusteeType = TRUSTEE_IS_GROUP; a.Trustee.ptstrName = (LPWSTR)sid;
    e = SetEntriesInAclW(1, &a, old, &fresh);
    if (!e) e = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, fresh, nullptr);
    if (fresh) LocalFree(fresh);
    LocalFree(sd);
    need(!e, "Cannot let the box use " + utf8(folder.filename()) + ": " + systemError(e));
}

namespace {
// Reads one end of a pipe until it closes. Output past the limit is thrown away, so a runaway program fills no memory.
std::thread drain(HANDLE from, std::string& into) {
    return std::thread([from, &into] {
        char buf[16384]; DWORD n;
        while (ReadFile(from, buf, sizeof buf, &n, nullptr) && n) if (into.size() < (32u << 20)) into.append(buf, n);
    });
}
struct Pipe {
    Handle read, write;
    Pipe() {
        SECURITY_ATTRIBUTES a{sizeof a, nullptr, TRUE}; HANDLE r, w;
        need(CreatePipe(&r, &w, &a, 1 << 16), "Cannot make a pipe"); read = Handle(r); write = Handle(w);
        SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    }
};
}
Sandbox::Result Sandbox::run(const Run& r) const {
    std::wstring line = wide(quote(utf8(r.program)));
    for (auto& a : r.args) line += L" " + wide(quote(a));
    need(line.size() < 32000, "The command line is too long");
    wchar_t windows[MAX_PATH]; GetWindowsDirectoryW(windows, MAX_PATH);
    std::map<std::wstring, std::wstring> vars;                 // Windows wants them sorted
    vars[L"SystemRoot"] = windows; vars[L"PATH"] = r.program.parent_path().wstring() + L";" + windows + L"\\system32";
    vars[L"TEMP"] = vars[L"TMP"] = r.temp.wstring();
    vars[L"LOCALAPPDATA"] = r.temp.wstring();                  // starting a box fails without this one
    for (auto& [k, v] : r.env) vars[wide(k)] = wide(v);
    std::wstring env; for (auto& [k, v] : vars) { env += k + L"=" + v; env += L'\0'; } env += L'\0';

    Pipe out, err;
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    Handle nothing(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr));
    SIZE_T size = 0; InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    std::string room(size, 0); auto* list = (LPPROC_THREAD_ATTRIBUTE_LIST)room.data();
    need(InitializeProcThreadAttributeList(list, 2, 0, &size), "Cannot prepare the box");
    struct End { LPPROC_THREAD_ATTRIBUTE_LIST l; ~End() { DeleteProcThreadAttributeList(l); } } end{list};
    SECURITY_CAPABILITIES caps{}; caps.AppContainerSid = sid;
    HANDLE given[3] = {out.write.h, err.write.h, nothing.h};
    need(UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps, sizeof caps, nullptr, nullptr) &&
         UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, given, nothing ? sizeof given : 2 * sizeof(HANDLE), nullptr, nullptr), "Cannot prepare the box");
    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION | (r.memory ? JOB_OBJECT_LIMIT_JOB_MEMORY : 0);
    lim.JobMemoryLimit = (SIZE_T)r.memory;
    need(job && SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &lim, sizeof lim), "Cannot prepare the box");
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_WRITECLIPBOARD |
        JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_EXITWINDOWS};
    SetInformationJobObject(job.h, JobObjectBasicUIRestrictions, &ui, sizeof ui);

    STARTUPINFOEXW si{}; si.StartupInfo.cb = sizeof si; si.lpAttributeList = list;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES; si.StartupInfo.hStdInput = nothing.h; si.StartupInfo.hStdOutput = out.write.h; si.StartupInfo.hStdError = err.write.h;
    PROCESS_INFORMATION pi{};
    auto begun = Clock::now();
    if (!CreateProcessW(r.program.c_str(), line.data(), nullptr, nullptr, TRUE,
            CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | (r.gentle ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS),
            env.data(), r.folder.c_str(), &si.StartupInfo, &pi))
        throw std::runtime_error("Cannot start " + utf8(r.program.filename()) + ": " + systemError());
    Handle process(pi.hProcess), thread(pi.hThread);
    if (!AssignProcessToJobObject(job.h, process.h)) { TerminateProcess(process.h, 1); throw std::runtime_error("Cannot put the program in its box: " + systemError()); }
    ResumeThread(thread.h);
    out.write = {}; err.write = {};
    Result res;
    auto a = drain(out.read.h, res.out), b = drain(err.read.h, res.err);
    for (;;) {
        if (WaitForSingleObject(process.h, 100) == WAIT_OBJECT_0) break;
        if (r.stop && *r.stop) res.stopped = true;
        else if (seconds(Clock::now() - begun) > r.limit) res.late = true;
        if (res.stopped || res.late) { TerminateJobObject(job.h, 1); WaitForSingleObject(process.h, 5000); break; }
    }
    DWORD code = 0; GetExitCodeProcess(process.h, &code); res.code = code;
    TerminateJobObject(job.h, 1);                              // children it left behind would keep the pipes open
    a.join(); b.join();
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION used{};
    if (QueryInformationJobObject(job.h, JobObjectBasicAccountingInformation, &used, sizeof used, nullptr)) res.cpu = double(used.TotalUserTime.QuadPart + used.TotalKernelTime.QuadPart) / 1e7;
    res.wall = seconds(Clock::now() - begun);
    return res;
}
}
