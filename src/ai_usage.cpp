#include "ai_usage.h"
#include "utc_time.h"
#include "app_version.h"
#include "json_reader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <string_view>
#include <vector>

namespace ai {
namespace {

constexpr DWORD QUERY_MS = 16000;
constexpr size_t MAX_OUTPUT = 256 * 1024;
constexpr short TERMINAL_COLUMNS = 120;
constexpr short TERMINAL_ROWS = 42;

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { Close(); }
    operator HANDLE() const { return value; }
    void Close() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); value = nullptr; }
};

std::wstring Env(const wchar_t* name) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    std::wstring value(n, L'\0');
    if (!n) return value;
    DWORD used = GetEnvironmentVariableW(name, value.data(), n);
    value.resize(used < n ? used : 0);
    return value;
}

std::wstring ClaudeWorkspacePath() {
    auto base = Env(L"LOCALAPPDATA");
    wchar_t full[MAX_PATH];
    DWORD length = GetFullPathNameW(base.c_str(), MAX_PATH, full, nullptr);
    if (!length || length >= MAX_PATH || base != full ||
        base.size() < 3 || base[1] != L':' || base[2] != L'\\') return {};
    return base + L"\\AIUsageMonitor\\ClaudeCode";
}

bool EnsureDirectory(const std::wstring& path) {
    if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

std::wstring EmptyWorkDir(std::wstring path) {
    if (path.empty() || !EnsureDirectory(path.substr(0, path.rfind(L'\\'))) || !EnsureDirectory(path))
        return {};
    WIN32_FIND_DATAW entry{};
    HANDLE search = FindFirstFileW((path + L"\\*").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? path : L"";
    do {
        if (wcscmp(entry.cFileName, L".") != 0 && wcscmp(entry.cFileName, L"..") != 0) {
            FindClose(search);
            return {};
        }
    } while (FindNextFileW(search, &entry));
    bool empty = GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(search);
    return empty ? path : L"";
}

std::wstring ClaudeWorkDir() { return EmptyWorkDir(ClaudeWorkspacePath()); }

std::wstring ClaudeArgs() {
    return LR"( --safe-mode --setting-sources "" --strict-mcp-config --mcp-config "{\"mcpServers\":{}}" --settings "{\"disableAllHooks\":true,\"language\":\"english\"}" --tools "" --no-chrome)";
}

std::wstring CliEnvironment(bool claude) {
    constexpr std::wstring_view HISTORY = L"CLAUDE_CODE_SKIP_PROMPT_HISTORY=";
    // The blanket nonessential-traffic flag also prevents /usage from refreshing
    // the account meters. Disable the updater without disabling quota reads.
    constexpr std::wstring_view UPDATE = L"DISABLE_AUTOUPDATER=";
    constexpr std::wstring_view NONINTERACTIVE = L"AGY_CLI_NONINTERACTIVE_HEADLESS=";
    std::vector<std::wstring> entries;
    if (claude) entries = {std::wstring(HISTORY) + L"1", std::wstring(UPDATE) + L"1"};
    else entries = {std::wstring(NONINTERACTIVE) + L"1"};
    auto env = GetEnvironmentStringsW();
    if (!env) return {};
    for (const wchar_t* entry = env; *entry; entry += wcslen(entry) + 1) {
        if (!claude && _wcsnicmp(entry, NONINTERACTIVE.data(), NONINTERACTIVE.size()) == 0) continue;
        if (claude && (_wcsnicmp(entry, HISTORY.data(), HISTORY.size()) == 0 ||
            _wcsnicmp(entry, UPDATE.data(), UPDATE.size()) == 0 ||
            _wcsnicmp(entry, L"CLAUDECODE=", 11) == 0)) continue;
        entries.emplace_back(entry);
    }
    FreeEnvironmentStringsW(env);
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    std::wstring block;
    for (const auto& entry : entries) {
        block += entry;
        block.push_back(L'\0');
    }
    return block;
}

std::wstring FindCli(Provider provider) {
    const wchar_t* exe = provider == Provider::Gemini ? L"agy.exe" :
                         provider == Provider::Claude ? L"claude.exe" : L"codex.exe";
    auto path = Env(L"PATH");
    for (size_t start = 0; start < path.size();) {
        size_t end = path.find(L';', start);
        auto dir = path.substr(start, end - start);
        if (dir.size() > 1 && dir.front() == L'"' && dir.back() == L'"')
            dir = dir.substr(1, dir.size() - 2);
        if (dir.size() > 2 && ((dir[1] == L':' && (dir[2] == L'\\' || dir[2] == L'/')) ||
                               dir.compare(0, 2, L"\\\\") == 0)) {
            auto candidate = dir + L"\\" + exe;
            DWORD attr = GetFileAttributesW(candidate.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) return candidate;
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    auto root = Env(provider == Provider::Claude ? L"USERPROFILE" : L"LOCALAPPDATA");
    if (root.empty()) return {};
    if (provider == Provider::Gemini) root += L"\\agy\\bin\\agy.exe";
    else root += provider == Provider::Claude ? L"\\.local\\bin\\claude.exe"
                                         : L"\\Programs\\OpenAI\\Codex\\bin\\codex.exe";
    return GetFileAttributesW(root.c_str()) == INVALID_FILE_ATTRIBUTES ? L"" : root;
}

std::wstring FindCodexDesktopCli() {
    auto root = Env(L"LOCALAPPDATA");
    if (root.empty()) return {};
    root += L"\\OpenAI\\Codex\\bin";
    WIN32_FIND_DATAW entry{};
    HANDLE find = FindFirstFileW((root + L"\\*").c_str(), &entry);
    if (find == INVALID_HANDLE_VALUE) return {};
    std::wstring newest;
    FILETIME newestTime{};
    do {
        std::wstring_view name(entry.cFileName);
        if (name.empty() || name.front() == L'.' || !(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        auto exe = root + L"\\" + entry.cFileName + L"\\codex.exe";
        WIN32_FILE_ATTRIBUTE_DATA file{};
        if (GetFileAttributesExW(exe.c_str(), GetFileExInfoStandard, &file) &&
            !(file.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
            (newest.empty() || CompareFileTime(&file.ftLastWriteTime, &newestTime) > 0)) {
            newest = std::move(exe);
            newestTime = file.ftLastWriteTime;
        }
    } while (FindNextFileW(find, &entry));
    FindClose(find);
    return newest;
}

// A short-lived child owns the installed CLI authentication. Only quota output is consumed.
class Cli {
    using CreateConsole = HRESULT (WINAPI*)(COORD, HANDLE, HANDLE, DWORD, HPCON*);
    using CloseConsole = void (WINAPI*)(HPCON);
    HPCON console_ = nullptr;
    CloseConsole closeConsole_ = nullptr;
    Handle process_, job_, input_, output_;
    ULONGLONG deadline_ = GetTickCount64() + QUERY_MS;
    HANDLE stop_;
    bool killChildren_ = false;

    // agy forks a detached `--bg-updater` whose `--version` child opens a visible console window.
    // The quota read needs only the main process, so end the other copies of its executable in the job.
    void KillChildren() {
        constexpr DWORD MAX_PIDS = 16;
        alignas(JOBOBJECT_BASIC_PROCESS_ID_LIST) char buffer[sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) +
                                                             MAX_PIDS * sizeof(ULONG_PTR)];
        auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buffer);
        if (!QueryInformationJobObject(job_, JobObjectBasicProcessIdList, list, sizeof(buffer), nullptr)) return;
        auto image = [](HANDLE process) {
            wchar_t path[MAX_PATH];
            DWORD size = MAX_PATH;
            return QueryFullProcessImageNameW(process, 0, path, &size) ? std::wstring(path, size) : std::wstring{};
        };
        auto self = image(process_);
        DWORD main = GetProcessId(process_);
        for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
            DWORD pid = (DWORD)list->ProcessIdList[i];
            if (pid == main || self.empty()) continue;
            Handle child{OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
            if (child.value && _wcsicmp(image(child).c_str(), self.c_str()) == 0) TerminateProcess(child, 1);
        }
    }

public:
    explicit Cli(HANDLE stop) : stop_(stop) {}
    ~Cli() {
        job_.Close();
        input_.Close();
        output_.Close();
        if (console_) closeConsole_(console_);
    }

    bool Start(const std::wstring& exe, Provider provider, bool agyChangelog = false) {
        bool terminal = provider == Provider::Claude;
        std::wstring cwd = terminal ? ClaudeWorkDir() : Env(L"USERPROFILE");
        bool gemini = provider == Provider::Gemini;
        if (gemini) {
            auto base = Env(L"LOCALAPPDATA");
            if (base.empty()) return false;
            cwd = EmptyWorkDir(base + L"\\AIUsageMonitor\\Antigravity");
        }
        if ((terminal || gemini) && cwd.empty()) return false;
        Handle childInput, childOutput;
        if (!CreatePipe(&childInput.value, &input_.value, nullptr, 0) ||
            !CreatePipe(&output_.value, &childOutput.value, nullptr, 0)) return false;

        if (terminal) {
            auto kernel = GetModuleHandleW(L"kernel32.dll");
            auto create = reinterpret_cast<CreateConsole>(GetProcAddress(kernel, "CreatePseudoConsole"));
            closeConsole_ = reinterpret_cast<CloseConsole>(GetProcAddress(kernel, "ClosePseudoConsole"));
            if (!create || !closeConsole_ ||
                FAILED(create({TERMINAL_COLUMNS, TERMINAL_ROWS}, childInput, childOutput, 0, &console_))) return false;
        } else if (!SetHandleInformation(childInput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
                   !SetHandleInformation(childOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
            return false;
        }

        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<unsigned char> storage(bytes);
        auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(attrs, 1, 0, &bytes)) return false;
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = attrs;
        HANDLE streamHandles[] = {childInput, childOutput};
        if (!terminal) {
            startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            startup.StartupInfo.hStdInput = childInput;
            startup.StartupInfo.hStdOutput = childOutput;
            startup.StartupInfo.hStdError = childOutput;
        }
        bool configured = terminal
            ? UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                        console_, sizeof(console_), nullptr, nullptr)
            : UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                        streamHandles, sizeof(streamHandles), nullptr, nullptr);

        std::wstring args = L"\"" + exe + L"\"";
        if (gemini) args += agyChangelog ? L" changelog" : L" -p /usage --output-format json";
        else args += terminal ? ClaudeArgs() + L" --ax-screen-reader" : L" app-server --listen stdio://";
        auto env = (terminal || gemini) ? CliEnvironment(terminal) : std::wstring{};
        if (gemini && env.empty()) { DeleteProcThreadAttributeList(attrs); return false; }
        PROCESS_INFORMATION info{};
        job_.value = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        bool ready = configured && job_.value &&
            SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        BOOL started = ready && CreateProcessW(exe.c_str(), args.data(), nullptr, nullptr, !terminal,
            EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                (terminal ? 0 : CREATE_NO_WINDOW),
            env.empty() ? nullptr : env.data(), cwd.empty() ? nullptr : cwd.c_str(),
            &startup.StartupInfo, &info);
        DeleteProcThreadAttributeList(attrs);
        if (!started) return false;
        process_.value = info.hProcess;
        Handle thread{info.hThread};
        if (!AssignProcessToJobObject(job_, process_) || ResumeThread(thread) == DWORD(-1)) {
            TerminateProcess(process_, 1);
            return false;
        }
        if (gemini) input_.Close();
        killChildren_ = gemini;
        return true;
    }

    bool Succeeded() const {
        DWORD code = 1;
        return WaitForSingleObject(process_, 200) == WAIT_OBJECT_0 && GetExitCodeProcess(process_, &code) && code == 0;
    }

    bool Send(std::string_view input) {
        DWORD written = 0;
        return WriteFile(input_, input.data(), (DWORD)input.size(), &written, nullptr) &&
            written == input.size();
    }

    bool Read(std::string& result, size_t maxOutput = MAX_OUTPUT) {
        if (killChildren_) KillChildren();
        DWORD available = 0;
        if (GetTickCount64() >= deadline_ || result.size() >= maxOutput ||
            (stop_ && WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) ||
            !PeekNamedPipe(output_, nullptr, 0, nullptr, &available, nullptr)) return false;
        if (!available) {
            if (WaitForSingleObject(process_, 30) == WAIT_TIMEOUT) return true;
            // A short-lived child can write its entire report immediately before exit.
            return PeekNamedPipe(output_, nullptr, 0, nullptr, &available, nullptr) && available;
        }
        char buffer[4096];
        DWORD received = 0;
        if (!ReadFile(output_, buffer, std::min<DWORD>(available, sizeof(buffer)), &received, nullptr))
            return false;
        result.append(buffer, received);
        return true;
    }
};

const json::Json* Object(const json::Json* parent, const char* field) {
    return parent && parent->type == json::Json::Obj ? parent->get(field) : nullptr;
}

bool Number(const json::Json* value, double expected) {
    return value && value->type == json::Json::Num && value->num == expected;
}

Reading ParseGemini(const std::string& output) {
    Reading reading{{-1, -1, true}, Connection::Unavailable};
    json::Json root;
    json::Parser parser{output.data(), output.data() + output.size()};
    if (!parser.parse(root)) return reading;
    parser.ws();
    auto is = [](const json::Json* field, const char* expected) {
        return field && field->type == json::Json::Str && field->str == expected;
    };
    const auto* command = root.get("command");
    const auto* groups = Object(Object(command, "data"), "groups");
    if (parser.p != parser.e || !is(root.get("status"), "SUCCESS") ||
        !is(Object(command, "name"), "usage") || !Number(root.get("num_turns"), 0) ||
        !Number(Object(root.get("usage"), "total_tokens"), 0) ||
        !groups || groups->type != json::Json::Arr) return reading;

    // Account quota buckets defined by the Antigravity usage report.
    struct Bucket { const char* group; const char* id; const char* window; Limit limit; };
    static constexpr Bucket known[] = {
        {"Gemini Models", "gemini-5h", "5h", FiveHours},
        {"Gemini Models", "gemini-weekly", "weekly", Week},
        {"Gemini 4 Argon", "gemini-argon-wtu-weekly", "weekly", ArgonWeek}
    };
    auto& usage = reading.usage;
    usage.fullSnapshot = true;
    for (const auto& group : groups->arr) {
        auto* buckets = group.get("buckets");
        if (!buckets || buckets->type != json::Json::Arr) continue;
        for (const auto& bucket : buckets->arr) {
            for (const auto& def : known) {
                if (!is(group.get("name"), def.group) || !is(bucket.get("id"), def.id) ||
                    !is(bucket.get("window"), def.window)) continue;
                const auto* left = bucket.get("remaining_fraction");
                if (!left || left->type != json::Json::Num || !(left->num >= 0 && left->num <= 1)) continue;
                int used = static_cast<int>(std::lround((1 - left->num) * 100));
                usage.used[def.limit] = left->num > 0 ? std::min(used, 99) : 100;
                const auto* reset = bucket.get("reset_time");
                auto ticks = reset && reset->type == json::Json::Str ? UtcFileTime(reset->str) : 0;
                constexpr ULONGLONG epoch = 116444736000000000ULL;
                usage.resetsAt[def.limit] = ticks > epoch ? (ticks - epoch) / 10000000 : 0;
            }
        }
    }
    reading.connection = usage.Available() ? Connection::Ready : Connection::NoLimits;
    return reading;
}

bool AgySupportsPrintUsage(std::string_view changelog) {
    // Older CLIs can pass /usage to the model as a prompt.
    // shortcut: read the bundled feature announcement until agy exposes a direct quota subcommand.
    return changelog.find("read-only slash commands in print mode, so `-p \"/usage\"`") !=
        std::string_view::npos;
}

Reading ReadGemini(const std::wstring& exe, HANDLE stop) {
    if (exe.empty()) {
        Reading missing;
        missing.usage.fullSnapshot = true;
        return missing;
    }
    Reading failure{{-1, -1, true}, Connection::Unavailable};
    // Hold the executable against replacement between capability discovery and /usage.
    Handle file{CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)};
    BY_HANDLE_FILE_INFORMATION info{};
    if (file == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file, &info)) return failure;
    // Only the Gemini polling worker accesses this cache.
    static BY_HANDLE_FILE_INFORMATION checked{};
    static std::wstring checkedPath;
    static bool supportsUsage;
    if (exe != checkedPath || info.dwVolumeSerialNumber != checked.dwVolumeSerialNumber ||
        info.nFileIndexHigh != checked.nFileIndexHigh || info.nFileIndexLow != checked.nFileIndexLow ||
        info.nFileSizeHigh != checked.nFileSizeHigh || info.nFileSizeLow != checked.nFileSizeLow ||
        CompareFileTime(&info.ftLastWriteTime, &checked.ftLastWriteTime) != 0) {
        Cli changelog(stop);
        if (!changelog.Start(exe, Provider::Gemini, true)) return failure;
        std::string notes;
        constexpr size_t maxChangelog = 1024 * 1024;
        while (changelog.Read(notes, maxChangelog)) {}
        if (!changelog.Succeeded()) return failure;
        checkedPath = exe;
        checked = info;
        supportsUsage = AgySupportsPrintUsage(notes);
    }
    if (!supportsUsage || (stop && WaitForSingleObject(stop, 0) != WAIT_TIMEOUT)) return failure;
    Cli cli(stop);
    if (!cli.Start(exe, Provider::Gemini)) return failure;
    std::string output;
    while (cli.Read(output)) {
        if (output.find("Authentication required") != std::string::npos ||
            output.find("authentication required") != std::string::npos) {
            failure.connection = Connection::SignIn;
            failure.usage.fullSnapshot = true;
            return failure;
        }
    }
    return cli.Succeeded() ? ParseGemini(output) : failure;
}

Usage ParseCodex(const json::Json* reply) {
    const auto* bucket = Object(Object(reply, "rateLimitsByLimitId"), "codex");
    if (!bucket) bucket = Object(reply, "rateLimits");
    Usage usage;
    for (const char* name : {"primary", "secondary"}) {
        const auto* window = Object(bucket, name);
        const auto* minutes = Object(window, "windowDurationMins");
        const auto* used = Object(window, "usedPercent");
        if (!used || used->type != json::Json::Num || !std::isfinite(used->num) || used->num < 0) continue;
        int percent = (int)std::min(100.0, used->num);
        const auto* reset = Object(window, "resetsAt");
        long long resetsAt = reset && reset->type == json::Json::Num &&
            reset->num > 0 && reset->num < 1e11 ? (long long)reset->num : 0;
        if (Number(minutes, 300)) {
            usage.used[ai::FiveHours] = percent;
            usage.resetsAt[0] = resetsAt;
        }
        if (Number(minutes, 10080)) {
            usage.used[ai::Week] = percent;
            usage.resetsAt[1] = resetsAt;
        }
    }
    return usage;
}

bool CodexNeedsSignIn(const json::Json* result) {
    const auto* account = Object(result, "account");
    const auto* auth = Object(result, "requiresOpenaiAuth");
    return (!account || account->type == json::Json::Null) &&
        auth && auth->type == json::Json::Bool && auth->num;
}

Reading ReadCodex(Cli& cli) {
    if (!cli.Send(R"({"id":1,"method":"initialize","params":{"clientInfo":{"name":"ai_usage_monitor","version":")"
                  AUM_VERSION_STRING R"("}}})" "\n"))
        return {{}, Connection::Unavailable};
    std::string response;
    size_t start = 0;
    while (cli.Read(response)) {
        size_t end;
        while ((end = response.find('\n', start)) != std::string::npos) {
            auto line = response.substr(start, end - start);
            start = end + 1;
            json::Json message;
            json::Parser parser{line.data(), line.data() + line.size()};
            if (!parser.parse(message)) continue;
            const auto* result = Object(&message, "result");
            const auto* id = Object(&message, "id");
            if (Number(id, 1) && result) {
                if (!cli.Send(R"({"method":"initialized"})" "\n"
                              R"({"id":2,"method":"account/read","params":{"refreshToken":false}})" "\n"))
                    return {{}, Connection::Unavailable};
            }
            if (Number(id, 2)) {
                if (CodexNeedsSignIn(result)) return {{}, Connection::SignIn};
                if (!cli.Send(R"({"id":3,"method":"account/rateLimits/read"})" "\n"))
                    return {{}, Connection::Unavailable};
            }
            if (Number(id, 3)) {
                auto usage = ParseCodex(result);
                return {usage, usage.Available() ? Connection::Ready : Connection::Unavailable};
            }
        }
    }
    return {{}, Connection::Unavailable};
}

// Rebuild the accessibility screen because ConPTY sends only the changed rows
// when Claude replaces the cached percentages with the refreshed values.
std::array<std::string, TERMINAL_ROWS> TerminalRows(const std::string& output) {
    std::array<std::string, TERMINAL_ROWS> rows;
    int row = 0, col = 0;
    for (size_t i = 0; i < output.size(); ++i) {
        unsigned char c = output[i];
        if (c == 27 && i + 1 < output.size()) {
            if (output[i + 1] == '[') {
                size_t first = i + 2;
                i = first;
                while (i < output.size() && (output[i] < '@' || output[i] > '~')) ++i;
                if (i == output.size()) break;
                char* next = nullptr;
                long n = std::strtol(output.c_str() + first, &next, 10);
                switch (output[i]) {
                    case 'H':
                    case 'f': {
                        long m = *next == ';' ? std::strtol(next + 1, nullptr, 10) : 1;
                        row = (int)std::clamp(n, 1L, (long)TERMINAL_ROWS) - 1;
                        col = (int)std::clamp(m, 1L, (long)TERMINAL_COLUMNS) - 1;
                        break;
                    }
                    case 'J':
                        if (n == 2 || n == 3) rows = {};
                        else if (n == 0) {
                            rows[row].resize(std::min(rows[row].size(), (size_t)col));
                            for (int j = row + 1; j < TERMINAL_ROWS; ++j) rows[j].clear();
                        }
                        break;
                    case 'K':
                        if (n == 2) rows[row].clear();
                        else if (n == 0) rows[row].resize(std::min(rows[row].size(), (size_t)col));
                        break;
                    case 'X': {
                        auto& line = rows[row];
                        if ((size_t)col < line.size()) {
                            auto count = std::min(line.size() - col, (size_t)std::max(1L, n));
                            line.replace(col, count, count, ' ');
                        }
                        break;
                    }
                }
            } else if (output[i + 1] == ']') {
                for (i += 2; i < output.size() && output[i] != '\a'; ++i) {
                    if (output[i] == 27 && i + 1 < output.size() && output[i + 1] == '\\') {
                        ++i;
                        break;
                    }
                }
            } else {
                ++i;
            }
        } else if (c == '\r') {
            col = 0;
        } else if (c == '\n') {
            if (row < TERMINAL_ROWS - 1) ++row;
            else {
                std::rotate(rows.begin(), rows.begin() + 1, rows.end());
                rows.back().clear();
            }
        } else if (c >= 32 && (c & 0xc0) != 0x80 && col < TERMINAL_COLUMNS) {
            // Usage labels and percentages are ASCII. Count other UTF-8 glyphs as one column.
            auto& line = rows[row];
            if ((size_t)col >= line.size()) line.resize(col + 1, ' ');
            line[col++] = c < 128 ? static_cast<char>(c) : ' ';
        }
    }
    return rows;
}

long long ParseClaudeReset(const std::string& row, time_t now) {
    auto label = row.find("Resets ");
    if (label == std::string::npos) label = row.find("resets ");
    if (label == std::string::npos) return 0;
    const char* clock = row.c_str() + label + sizeof("Resets ") - 1;
    // Claude prints an en-US clock in the local time zone, with a date for weekly limits.
    std::tm local{};
    if (localtime_s(&local, &now) != 0) return 0;
    char month[4]{};
    int day = 0, year = 0, consumed = 0;
    if (std::sscanf(clock, "%3[A-Za-z] %2d, %n", month, &day, &consumed) == 2 && consumed) {
        constexpr std::string_view months = "JanFebMarAprMayJunJulAugSepOctNovDec";
        auto index = months.find(month);
        if (index == std::string_view::npos || index % 3 != 0 || day < 1 || day > 31) return 0;
        const int resetMonth = static_cast<int>(index / 3);
        if (resetMonth < local.tm_mon) ++local.tm_year;
        local.tm_mon = resetMonth;
        local.tm_mday = day;
        clock += consumed;
        consumed = 0;
        if (std::sscanf(clock, "%4d, %n", &year, &consumed) == 1 && consumed) {
            if (year < 1970) return 0;
            local.tm_year = year - 1900;
            clock += consumed;
        }
    }

    int hour = 0, minute = 0;
    char period[3]{};
    consumed = 0;
    if (std::sscanf(clock, "%2d:%2d %2[apmAPM]%n", &hour, &minute, period, &consumed) != 3) {
        minute = 0;
        if (std::sscanf(clock, "%2d %2[apmAPM]%n", &hour, period, &consumed) != 2) return 0;
    }
    const bool pm = _stricmp(period, "pm") == 0;
    if ((!pm && _stricmp(period, "am") != 0) || hour < 1 || hour > 12 ||
        minute < 0 || minute >= 60 || (clock[consumed] && clock[consumed] != ' ')) return 0;

    local.tm_hour = hour % 12 + (pm ? 12 : 0);
    local.tm_min = minute;
    local.tm_sec = 0;
    local.tm_isdst = -1;
    auto reset = std::mktime(&local);
    if (day && local.tm_mday != day) return 0;
    if (!day && reset >= 0 && reset < now) {
        ++local.tm_mday;
        local.tm_isdst = -1;
        reset = std::mktime(&local);
    }
    return reset >= now ? reset : 0;
}

Usage ParseClaude(const std::array<std::string, TERMINAL_ROWS>& rows, bool& refreshing,
                  time_t now = std::time(nullptr)) {
    Usage usage;
    refreshing = false;
    for (size_t i = 0; i + 1 < rows.size(); ++i) {
        const auto& title = rows[i];
        if (title.find("Refreshing usage") != std::string::npos) refreshing = true;
        bool session = title.find("Current session") != std::string::npos;
        bool week = title.find("Current week (all models)") != std::string::npos;
        if (!session && !week) continue;
        // Claude Code 2.1.353+ prints "Current session: 2% used ... resets 3:10pm" on one row.
        const auto& meter = title.find("% used") != std::string::npos ? title : rows[i + 1];
        size_t end = meter.find("% used");
        if (end == std::string::npos) continue;
        size_t start = end;
        while (start && meter[start - 1] >= '0' && meter[start - 1] <= '9') --start;
        if (end - start < 1 || end - start > 3) continue;
        (session ? usage.used[ai::FiveHours] : usage.used[ai::Week]) = std::min(100, std::stoi(meter.substr(start)));
        auto reset = ParseClaudeReset(title, now);
        if (!reset && i + 2 < rows.size()) {
            const auto& detail = rows[i + 2];
            auto first = detail.find_first_not_of(' ');
            if (first != std::string::npos && detail.compare(first, 7, "Resets ") == 0)
                reset = ParseClaudeReset(detail, now);
        }
        // Allow for daylight saving changes in the duration of a calendar week.
        const int window = session ? 5 * 3600 : 7 * 86400 + 3600;
        if (reset > now + window) reset = 0;
        usage.resetsAt[session ? 0 : 1] = reset;
    }
    return usage;
}

bool ContainsText(const std::array<std::string, TERMINAL_ROWS>& rows, const char* text) {
    return std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
        return row.find(text) != std::string::npos;
    });
}

enum class ClaudeStartup { Waiting, NeedsSetup, NeedsSignIn, Ready };

ClaudeStartup ClaudeStartupState(const std::array<std::string, TERMINAL_ROWS>& rows) {
    if (ContainsText(rows, "Select login method") || ContainsText(rows, "Please run /login") ||
        ContainsText(rows, "Not logged in")) return ClaudeStartup::NeedsSignIn;
    if (ContainsText(rows, "Choose the text style") || ContainsText(rows, "Quick safety check") ||
        ContainsText(rows, "Do you trust the files in this folder?") ||
        ContainsText(rows, "Yes, I trust this folder"))
        return ClaudeStartup::NeedsSetup;
    for (const auto& row : rows) {
        if (row.find('$') != std::string::npos && row.find_first_not_of(" $") == std::string::npos)
            return ClaudeStartup::Ready;
    }
    return ClaudeStartup::Waiting;
}

Reading ReadClaude(Cli& cli) {
    std::string output;
    size_t processed = 0;
    bool typed = false, submitted = false, refreshing = false;
    ULONGLONG lastChange = 0;
    Usage usage;
    while (cli.Read(output)) {
        if (processed != output.size()) {
            processed = output.size();
            lastChange = GetTickCount64();
            auto rows = TerminalRows(output);
            if (submitted) {
                usage = ParseClaude(rows, refreshing);
            } else {
                auto startup = ClaudeStartupState(rows);
                if (startup == ClaudeStartup::NeedsSetup) return {{}, Connection::Setup};
                if (startup == ClaudeStartup::NeedsSignIn) return {{}, Connection::SignIn};
                if (!typed && startup == ClaudeStartup::Ready) {
                    if (!cli.Send("/usage")) return {{}, Connection::Unavailable};
                    typed = true;
                }
                // Confirm the built-in command in autocomplete before pressing Enter.
                // Claude Code 2.1.353+ announces only "[N suggestions]" in screen reader mode.
                if (typed && (ContainsText(rows, "Show session cost, plan usage") ||
                              ContainsText(rows, " suggestion"))) {
                    if (!cli.Send("\r")) return {{}, Connection::Unavailable};
                    submitted = true;
                }
            }
        }
        if (usage.Available() && !refreshing && GetTickCount64() - lastChange >= 250)
            return {usage, Connection::Ready};
    }
    if (refreshing) return {{}, Connection::Waiting};
    return {usage, usage.Available() ? Connection::Ready : Connection::Unavailable};
}

} // namespace

std::wstring ClaudeTrustWorkspace(bool enable) {
    return enable ? ClaudeWorkDir() : ClaudeWorkspacePath();
}

const wchar_t* Name(Provider provider) {
    switch (provider) {
        case Provider::Claude: return L"Claude";
        case Provider::Codex: return L"Codex";
        case Provider::Gemini: return L"Gemini";
    }
    return L"";
}

bool IsInstalled(Provider provider) {
    return !FindCli(provider).empty() ||
        (provider == Provider::Codex && !FindCodexDesktopCli().empty());
}

Reading Poll(Provider provider, HANDLE stop) {
    if (provider == Provider::Gemini) return ReadGemini(FindCli(provider), stop);
    auto read = [&](const std::wstring& exe) {
        if (exe.empty()) return Reading{};
        Reading reading{{}, Connection::Unavailable};
        Cli cli(stop);
        if (cli.Start(exe, provider))
            reading = provider == Provider::Claude ? ReadClaude(cli) : ReadCodex(cli);
        reading.usage.installed = true;
        return reading;
    };
    auto exe = FindCli(provider);
    auto usage = read(exe);
    if (provider == Provider::Codex && !usage.usage.Available() &&
        (!stop || WaitForSingleObject(stop, 0) == WAIT_TIMEOUT)) {
        auto desktop = FindCodexDesktopCli();
        if (!desktop.empty() && _wcsicmp(exe.c_str(), desktop.c_str()) != 0) {
            auto fallback = read(desktop);
            if (fallback.connection != Connection::Unavailable || usage.connection != Connection::SignIn)
                usage = fallback;
        }
    }
    return usage;
}

bool OpenClaudeSetup() {
    auto exe = FindCli(Provider::Claude);
    auto dir = ClaudeWorkDir();
    if (exe.empty() || dir.empty()) return false;
    auto args = L"\"" + exe + L"\"" + ClaudeArgs();
    auto env = CliEnvironment(true);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(exe.c_str(), args.data(), nullptr, nullptr, FALSE,
                        CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT,
                        env.empty() ? nullptr : env.data(), dir.c_str(), &startup, &info)) return false;
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
    return true;
}

bool PrepareClaudeSetup() {
    auto exe = FindCli(Provider::Claude);
    if (exe.empty()) return false;
    auto startup = ClaudeStartup::Waiting;
    {
        Cli cli(nullptr);
        if (!cli.Start(exe, Provider::Claude)) return false;
        std::string output;
        size_t processed = 0;
        while (cli.Read(output)) {
            if (output.size() == processed) continue;
            processed = output.size();
            startup = ClaudeStartupState(TerminalRows(output));
            if (startup != ClaudeStartup::Waiting) break;
        }
    }
    return startup == ClaudeStartup::Ready ||
        ((startup == ClaudeStartup::NeedsSetup || startup == ClaudeStartup::NeedsSignIn) && OpenClaudeSetup());
}

} // namespace ai
