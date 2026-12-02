#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include "memestudio_plugin_kit.hpp"
#include "../vendor/nlohmann/json.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using Json = nlohmann::json;
namespace pk = meme::plugin_kit;

constexpr const char* kPluginId = "memestudio.universal-mcp";
constexpr const char* kMcpProtocolVersion = "2025-03-26";

struct McpBridgePolicy {
    bool autoStart = true;
    uint16_t port = 18288;
    bool requireAuth = true;
    std::string authToken;
    bool allowInspect = true;
    bool allowModels = true;
    bool allowReplace = false;
    bool allowDraw = false;
    bool allowRetouch = false;
    bool allowSwitchModel = false;
    bool autoRefreshLog = true;
    std::vector<std::string> allowedModels;
    int maxPerTask = 8;
    int maxPerDay = 32;
};

std::string currentUtcDateIso() {
    std::time_t now = std::time(nullptr);
    std::tm utcTm{};
    gmtime_s(&utcTm, &now);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  utcTm.tm_year + 1900, utcTm.tm_mon + 1, utcTm.tm_mday);
    return buf;
}

std::string currentLocalTimestamp() {
    std::time_t now = std::time(nullptr);
    std::tm localTm{};
    localtime_s(&localTm, &now);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  localTm.tm_year + 1900, localTm.tm_mon + 1, localTm.tm_mday,
                  localTm.tm_hour, localTm.tm_min, localTm.tm_sec);
    return buf;
}

pk::fs::path currentModuleDir() {
    HMODULE hMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&currentModuleDir),
            &hMod) || !hMod) {
        return {};
    }
    std::wstring buf(32768, L'\0');
    DWORD len = GetModuleFileNameW(hMod, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) return {};
    buf.resize(len);
    return pk::fs::path(buf).parent_path();
}

std::wstring quoteCliArg(std::wstring_view a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring_view::npos) return std::wstring(a);
    std::wstring q = L"\"";
    for (wchar_t ch : a) {
        if (ch == L'"') q += L"\\\"";
        else q.push_back(ch);
    }
    q.push_back(L'"');
    return q;
}

pk::fs::path siblingCliExecutablePath() {
    std::wstring buf(32768, L'\0');
    DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) return {};
    buf.resize(len);
    return pk::fs::path(buf).parent_path() / L"MemeStudio-cli.exe";
}

bool copyUtf8ToClipboard(HWND owner, std::string_view utf8) noexcept {
    try {
        std::wstring wide = pk::utf8ToWideLossy(utf8);
        if (!OpenClipboard(owner)) return false;
        EmptyClipboard();
        size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!hMem) {
            CloseClipboard();
            return false;
        }
        void* dst = GlobalLock(hMem);
        if (dst) {
            std::memcpy(dst, wide.c_str(), bytes);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        } else {
            GlobalFree(hMem);
        }
        CloseClipboard();
        return true;
    } catch (...) {
        return false;
    }
}

std::string toLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

class SelfHealingQuotaLedger {
    pk::fs::path ledgerPath_;
    mutable std::mutex mutex_;
public:
    explicit SelfHealingQuotaLedger(pk::fs::path path) : ledgerPath_(std::move(path)) {}

    int usedToday() const {
        std::lock_guard lock(mutex_);
        return readCountUnlocked(currentUtcDateIso());
    }

    void checkCanSpend(int count, const McpBridgePolicy& policy) const {
        if (count < 1) return;
        if (count > policy.maxPerTask) {
            throw pk::PluginError("单次请求数量 (" + std::to_string(count) +
                                  ") 超出单任务配额上限 (" + std::to_string(policy.maxPerTask) + ")");
        }
        std::lock_guard lock(mutex_);
        int used = readCountUnlocked(currentUtcDateIso());
        if (used + count > policy.maxPerDay) {
            throw pk::PluginError("今日配额不足（已用 " + std::to_string(used) +
                                  " / 上限 " + std::to_string(policy.maxPerDay) + "）");
        }
    }

    int recordSpend(int count) {
        if (count <= 0) return usedToday();
        std::lock_guard lock(mutex_);
        std::string today = currentUtcDateIso();
        int nextUsed = readCountUnlocked(today) + count;
        Json j{{"utc_date", today}, {"used", nextUsed}};
        std::string dumped = j.dump(2);
        pk::writeFileAtomic(ledgerPath_, std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(dumped.data()), dumped.size()));
        return nextUsed;
    }

private:
    int readCountUnlocked(const std::string& today) const noexcept {
        try {
            if (!pk::fs::exists(ledgerPath_)) return 0;
            auto raw = pk::readFileBytes(ledgerPath_, 16 * 1024);
            auto j = Json::parse(raw.begin(), raw.end());
            if (j.value("utc_date", std::string()) != today) return 0;
            return std::max(0, j.value("used", 0));
        } catch (...) {
            return 0;
        }
    }
};

struct UniversalMcpPlugin {
    pk::HostClient host;
    mutable std::mutex mutex;
    mutable std::mutex logMutex;
    McpBridgePolicy policy;
    SelfHealingQuotaLedger ledger;

    bool wsaReady = false;
    std::atomic_bool stopRequested{false};
    std::atomic_bool serverRunning{false};
    std::atomic<uint16_t> activePort{0};
    std::thread serverThread;

    explicit UniversalMcpPlugin(const MemeStudioHostV2* h)
        : host(h, kPluginId),
          ledger(host.dataDir() / L"quota_ledger.json") {
        WSADATA wsa{};
        wsaReady = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
        policy.authToken = "mcp-" + pk::randomHex(16);
        loadPolicyFromDisk();
        if (policy.autoStart) {
            try {
                startServer();
                if (serverRunning.load(std::memory_order_acquire)) {
                    appendCallLog("通用 MCP 本地 HTTP 服务端已自动启动，端口 " +
                                  std::to_string(activePort.load(std::memory_order_acquire)));
                }
            } catch (const std::exception& e) {
                appendCallLog(std::string("自动启动 MCP 服务失败：") + e.what());
            }
        }
    }

    ~UniversalMcpPlugin() {
        stopServer();
        if (wsaReady) WSACleanup();
    }

    pk::fs::path policyPath() const { return host.dataDir() / L"policy.json"; }
    pk::fs::path runtimeMetaPath() const { return host.dataDir() / L"mcp-runtime.json"; }
    pk::fs::path logFilePath() const { return host.dataDir() / L"mcp-calls.log"; }
    pk::fs::path stdioBridgePath() const { return currentModuleDir() / L"resources" / L"mcp-stdio-bridge.mjs"; }

    static Json declarativeUiSchema() {
        return Json{
            {"schema_version", 1},
            {"plugin_id", kPluginId},
            {"title", "通用 MCP 调用配置"},
            {"submit_command", "configure"},
            {"sections", Json::array({
                {{"id", "port"}, {"type", "int"}, {"label", "本地监听端口 (127.0.0.1)"}, {"min", 1024}, {"max", 65535}, {"default", 18288}},
                {{"id", "auto_start"}, {"type", "bool"}, {"label", "启用插件时自动启动 MCP 服务端"}, {"default", true}},
                {{"id", "require_auth"}, {"type", "bool"}, {"label", "启用 Bearer Token 鉴权保护"}, {"default", true}},
                {{"id", "allow_inspect"}, {"type", "bool"}, {"label", "允许 memestudio_inspect 图像探测"}, {"default", true}},
                {{"id", "allow_models"}, {"type", "bool"}, {"label", "允许 memestudio_models 模型查询"}, {"default", true}},
                {{"id", "allow_replace"}, {"type", "bool"}, {"label", "允许 memestudio_replace 角色替换"}, {"default", false}},
                {{"id", "allow_draw"}, {"type", "bool"}, {"label", "允许 memestudio_draw 提示词生图"}, {"default", false}},
                {{"id", "allow_retouch"}, {"type", "bool"}, {"label", "允许 memestudio_retouch 图像精修"}, {"default", false}},
                {{"id", "allow_switch_model"}, {"type", "bool"}, {"label", "允许外部调用覆盖模型名"}, {"default", false}},
                {{"id", "max_per_task"}, {"type", "int"}, {"label", "单次任务生成上限"}, {"min", 1}, {"max", 1000}, {"default", 8}},
                {{"id", "max_per_day"}, {"type", "int"}, {"label", "每日配额上限"}, {"min", 1}, {"max", 10000}, {"default", 32}},
                {{"id", "auto_refresh_log"}, {"type", "bool"}, {"label", "自动刷新调用日志"}, {"default", true}}
            })}
        };
    }

    void appendCallLog(std::string_view line) const noexcept {
        try {
            std::lock_guard lk(logMutex);
            pk::fs::create_directories(logFilePath().parent_path());
            std::ofstream ofs(logFilePath(), std::ios::binary | std::ios::app);
            if (!ofs) return;
            std::string entry = "[" + currentLocalTimestamp() + "] " + std::string(line) + "\r\n";
            ofs.write(entry.data(), static_cast<std::streamsize>(entry.size()));
        } catch (...) {}
    }

    static Json policyToPublicJson(const McpBridgePolicy& p) {
        return Json{
            {"auto_start", p.autoStart},
            {"port", p.port},
            {"require_auth", p.requireAuth},
            {"allow_inspect", p.allowInspect},
            {"allow_models", p.allowModels},
            {"allow_replace", p.allowReplace},
            {"allow_draw", p.allowDraw},
            {"allow_retouch", p.allowRetouch},
            {"allow_switch_model", p.allowSwitchModel},
            {"auto_refresh_log", p.autoRefreshLog},
            {"allowed_models", p.allowedModels},
            {"max_per_task", p.maxPerTask},
            {"max_per_day", p.maxPerDay}
        };
    }

    McpBridgePolicy policyFromJson(const Json& j, const McpBridgePolicy& fallback) const {
        McpBridgePolicy p = fallback;
        p.autoStart        = j.value("auto_start", p.autoStart);
        if (j.contains("port")) {
            int rawPort = j["port"].get<int>();
            if (rawPort < 1024 || rawPort > 65535) throw pk::PluginError("MCP 监听端口必须在 1024..65535 之间");
            p.port = static_cast<uint16_t>(rawPort);
        }
        p.requireAuth      = j.value("require_auth", p.requireAuth);
        if (j.contains("auth_token") && j["auth_token"].is_string() && !j["auth_token"].get<std::string>().empty()) {
            p.authToken = j["auth_token"].get<std::string>();
        } else if (j.contains("encrypted_token") && j["encrypted_token"].is_string() && !j["encrypted_token"].get<std::string>().empty()) {
            try { p.authToken = host.unprotectSecret(j["encrypted_token"].get<std::string>()); } catch (...) {}
        }
        p.allowInspect     = j.value("allow_inspect", p.allowInspect);
        p.allowModels      = j.value("allow_models", p.allowModels);
        p.allowReplace     = j.value("allow_replace", p.allowReplace);
        p.allowDraw        = j.value("allow_draw", p.allowDraw);
        p.allowRetouch     = j.value("allow_retouch", p.allowRetouch);
        p.allowSwitchModel = j.value("allow_switch_model", p.allowSwitchModel);
        p.autoRefreshLog   = j.value("auto_refresh_log", p.autoRefreshLog);
        p.maxPerTask       = std::clamp(j.value("max_per_task", p.maxPerTask), 1, 10000);
        p.maxPerDay        = std::clamp(j.value("max_per_day", p.maxPerDay), 1, 10000);
        if (j.contains("allowed_models") && j["allowed_models"].is_array()) {
            p.allowedModels.clear();
            for (const auto& m : j["allowed_models"]) {
                if (m.is_string() && !pk::trimAscii(m.get<std::string>()).empty()) {
                    p.allowedModels.push_back(pk::trimAscii(m.get<std::string>()));
                }
            }
        }
        return p;
    }

    void loadPolicyFromDisk() {
        try {
            if (!pk::fs::exists(policyPath())) return;
            auto raw = pk::readFileBytes(policyPath(), 64 * 1024);
            policy = policyFromJson(Json::parse(raw.begin(), raw.end()), policy);
        } catch (...) {}
    }

    void writeRuntimeMetaLocked() const noexcept {
        try {
            uint16_t portNow = activePort.load(std::memory_order_acquire);
            if (portNow == 0) portNow = policy.port;
            Json rt{
                {"endpoint", "http://127.0.0.1:" + std::to_string(portNow) + "/mcp"},
                {"port", portNow},
                {"token", policy.requireAuth ? policy.authToken : ""}
            };
            std::string dumped = rt.dump(2);
            pk::writeFileAtomic(runtimeMetaPath(), std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(dumped.data()), dumped.size()));
        } catch (...) {}
    }

    void savePolicyToDisk(const McpBridgePolicy& next) {
        Json disk = policyToPublicJson(next);
        disk["encrypted_token"] = host.protectSecret(next.authToken);
        std::string dumped = disk.dump(2);
        pk::writeFileAtomic(policyPath(), std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(dumped.data()), dumped.size()));
        std::lock_guard lock(mutex);
        policy = next;
        writeRuntimeMetaLocked();
    }

    Json buildClientConfigJson() const {
        McpBridgePolicy snap;
        {
            std::lock_guard lk(mutex);
            snap = policy;
        }
        uint16_t p = activePort.load(std::memory_order_acquire);
        if (p == 0) p = snap.port;
        std::string endpoint = "http://127.0.0.1:" + std::to_string(p) + "/mcp";

        Json httpEntry{{"url", endpoint}};
        if (snap.requireAuth && !snap.authToken.empty()) {
            httpEntry["headers"] = Json{{"Authorization", "Bearer " + snap.authToken}};
        }
        Json httpConfig{{"mcpServers", {{"memestudio", httpEntry}}}};

        Json stdioConfig{
            {"mcpServers", {
                {"memestudio", {
                    {"command", "node"},
                    {"args", Json::array({pk::wideToUtf8(stdioBridgePath().wstring())})}
                }}
            }}
        };

        return Json{
            {"endpoint", endpoint},
            {"stdio_bridge", pk::wideToUtf8(stdioBridgePath().wstring())},
            {"http_config", httpConfig},
            {"stdio_config", stdioConfig}
        };
    }

    Json statusJson() const {
        McpBridgePolicy snap;
        {
            std::lock_guard lk(mutex);
            snap = policy;
        }
        uint16_t p = activePort.load(std::memory_order_acquire);
        if (p == 0) p = snap.port;
        return Json{
            {"plugin_id", kPluginId},
            {"protocol_version", kMcpProtocolVersion},
            {"running", serverRunning.load(std::memory_order_acquire)},
            {"port", p},
            {"endpoint", "http://127.0.0.1:" + std::to_string(p) + "/mcp"},
            {"stdio_bridge", pk::wideToUtf8(stdioBridgePath().wstring())},
            {"policy", policyToPublicJson(snap)},
            {"used_today", ledger.usedToday()},
            {"utc_date", currentUtcDateIso()}
        };
    }

    static Json mcpToolsListJson() {
        return Json::array({
            {
                {"name", "memestudio_status"},
                {"description", "Query MemeStudio Universal MCP bridge status, active permissions, and daily quota usage."},
                {"inputSchema", {{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}}}
            },
            {
                {"name", "memestudio_inspect"},
                {"description", "Inspect local PNG/JPG/WebP/GIF image metadata (width, height, frame count, animated flag) without full decode."},
                {"inputSchema", {
                    {"type", "object"},
                    {"properties", {{"path", {{"type", "string"}, {"description", "Absolute local path to the image or GIF file"}}}}},
                    {"required", Json::array({"path"})},
                    {"additionalProperties", false}
                }}
            },
            {
                {"name", "memestudio_models"},
                {"description", "List available image generation models from the currently active MemeStudio endpoint."},
                {"inputSchema", {{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}}}
            },
            {
                {"name", "memestudio_replace"},
                {"description", "Replace the main character in a static image or animated GIF with a target character reference."},
                {"inputSchema", {
                    {"type", "object"},
                    {"properties", {
                        {"source", {{"type", "string"}, {"description", "Source meme image or GIF path"}}},
                        {"character", {{"type", "string"}, {"description", "Target character reference image path"}}},
                        {"instruction", {{"type", "string"}, {"description", "Optional extra editing instruction"}}},
                        {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}, {"default", 1}}},
                        {"max_frames", {{"type", "integer"}, {"minimum", 0}, {"maximum", 600}}},
                        {"model", {{"type", "string"}, {"description", "Optional model override if allowed"}}},
                        {"output_parent", {{"type", "string"}, {"description", "Optional output parent directory"}}},
                        {"confirmed", {{"type", "boolean"}, {"description", "Must be true to confirm image generation"}}}
                    }},
                    {"required", Json::array({"source", "character", "confirmed"})}
                }}
            },
            {
                {"name", "memestudio_draw"},
                {"description", "Generate a new image or sticker from a text prompt via MemeStudio."},
                {"inputSchema", {
                    {"type", "object"},
                    {"properties", {
                        {"prompt", {{"type", "string"}, {"description", "Image generation prompt"}}},
                        {"size", {{"type", "string"}, {"description", "Image size such as 1024x1024, 512x512, or auto"}}},
                        {"quality", {{"type", "string"}}},
                        {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}, {"default", 1}}},
                        {"model", {{"type", "string"}}},
                        {"output_parent", {{"type", "string"}}},
                        {"confirmed", {{"type", "boolean"}, {"description", "Must be true to confirm image generation"}}}
                    }},
                    {"required", Json::array({"prompt", "confirmed"})}
                }}
            },
            {
                {"name", "memestudio_retouch"},
                {"description", "Retouch an existing image using prompt-guided editing or localized region redraw."},
                {"inputSchema", {
                    {"type", "object"},
                    {"properties", {
                        {"source", {{"type", "string"}, {"description", "Source image or GIF path"}}},
                        {"instruction", {{"type", "string"}, {"description", "Retouching instruction"}}},
                        {"mode", {{"type", "string"}, {"enum", Json::array({"prompt", "region"})}, {"default", "prompt"}}},
                        {"region", {
                            {"type", "object"},
                            {"properties", {
                                {"x", {{"type", "number"}}},
                                {"y", {{"type", "number"}}},
                                {"width", {{"type", "number"}}},
                                {"height", {{"type", "number"}}}
                            }}
                        }},
                        {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}, {"default", 1}}},
                        {"model", {{"type", "string"}}},
                        {"output_parent", {{"type", "string"}}},
                        {"confirmed", {{"type", "boolean"}, {"description", "Must be true to confirm image retouching"}}}
                    }},
                    {"required", Json::array({"source", "instruction", "confirmed"})}
                }}
            }
        });
    }

    Json readWorkspaceProvider() const {
        MemeStudioBytesV2 wsBytes{};
        if (host.raw()->get_workspace_state &&
            host.raw()->get_workspace_state(host.raw()->host_ctx, &wsBytes) == 0) {
            try {
                auto ws = Json::parse(host.consumeBytesToString(wsBytes));
                if (ws.contains("provider") && ws["provider"].is_object()) {
                    return ws["provider"];
                }
            } catch (...) {}
        }
        return Json::object();
    }

    void checkModelOverrideAllowed(const std::string& requestedModel, const McpBridgePolicy& snap) const {
        if (requestedModel.empty()) return;
        if (!snap.allowSwitchModel) {
            throw pk::PluginError("当前权限策略禁止外部 MCP 调用覆盖模型名称");
        }
        if (!snap.allowedModels.empty() &&
            std::find(snap.allowedModels.begin(), snap.allowedModels.end(), requestedModel) == snap.allowedModels.end()) {
            throw pk::PluginError("模型不在允许白名单内：" + requestedModel);
        }
    }

    pk::fs::path createIsolatedRunFolder(const Json& args) const {
        pk::fs::path outParent = args.contains("output_parent") && args["output_parent"].is_string() &&
                                 !pk::trimAscii(args["output_parent"].get<std::string>()).empty()
            ? pk::fs::path(pk::utf8ToWideStrict(args["output_parent"].get<std::string>()))
            : (host.dataDir() / L"runs");
        pk::fs::path runDir = outParent / (L"mcp-run-" + pk::utf8ToWideStrict(pk::randomHex(6)));
        pk::fs::create_directories(runDir);
        return runDir;
    }

    Json runSiblingCliSubcommand(const std::vector<std::wstring>& cliArgs, const pk::fs::path& runDir) const {
        pk::fs::path cliExe = siblingCliExecutablePath();
        if (cliExe.empty() || !pk::fs::is_regular_file(cliExe)) {
            throw pk::PluginError("未找到同目录 MemeStudio-cli.exe 执行器");
        }
        pk::fs::path outLog = runDir / L"cli-stdout.json";
        pk::fs::path errLog = runDir / L"cli-stderr.txt";

        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        HANDLE hOut = CreateFileW(outLog.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE hErr = CreateFileW(errLog.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

        std::wstring cmdLine = quoteCliArg(cliExe.wstring());
        for (const auto& a : cliArgs) {
            cmdLine.push_back(L' ');
            cmdLine += quoteCliArg(a);
        }

        STARTUPINFOW si{sizeof(STARTUPINFOW)};
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput  = hNul;
        si.hStdOutput = hOut;
        si.hStdError  = hErr;

        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(
            cliExe.c_str(), cmdLine.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, runDir.c_str(), &si, &pi);
        if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
        if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
        if (hErr != INVALID_HANDLE_VALUE) CloseHandle(hErr);
        if (!ok) {
            throw pk::PluginError("启动 MemeStudio-cli 失败");
        }

        WaitForSingleObject(pi.hProcess, 600000);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        std::string stdoutText = pk::readFileTailLossyUtf8(outLog, 64 * 1024);
        std::string stderrText = pk::trimAscii(pk::readFileTailLossyUtf8(errLog, 16 * 1024));
        std::error_code ec;
        pk::fs::remove(outLog, ec);
        pk::fs::remove(errLog, ec);

        if (code != 0) {
            throw pk::PluginError(stderrText.empty() ? "子任务执行失败" : stderrText);
        }
        return Json::parse(stdoutText);
    }

    Json executeToolCall(const std::string& toolName, const Json& args) {
        McpBridgePolicy snap;
        {
            std::lock_guard lock(mutex);
            snap = policy;
        }

        if (toolName == "memestudio_status") {
            return statusJson();
        }
        if (toolName == "memestudio_inspect") {
            if (!snap.allowInspect) throw pk::PluginError("当前权限策略未允许 memestudio_inspect 操作");
            std::string pathUtf8 = args.at("path").get<std::string>();
            MemeStudioBytesV2 metaBytes{}, errBytes{};
            if (host.raw()->probe_media(host.raw()->host_ctx, pathUtf8.c_str(), &metaBytes, &errBytes) != 0) {
                throw pk::PluginError(host.consumeBytesToString(errBytes));
            }
            return Json::parse(host.consumeBytesToString(metaBytes));
        }
        if (toolName == "memestudio_models") {
            if (!snap.allowModels) throw pk::PluginError("当前权限策略未开启 memestudio_models 授权");
            Json prov = readWorkspaceProvider();
            std::string baseUrl = pk::trimAscii(prov.value("base_url", std::string()));
            if (baseUrl.empty()) throw pk::PluginError("MemeStudio 主界面尚未配置接口地址");
            while (!baseUrl.empty() && baseUrl.back() == '/') baseUrl.pop_back();
            std::string modelsUrl = baseUrl.ends_with("/v1") ? (baseUrl + "/models") : (baseUrl + "/v1/models");

            Json spec{
                {"url", modelsUrl},
                {"method", "GET"},
                {"timeout_seconds", 20},
                {"allow_loopback_http", true},
                {"headers", {{"Authorization", "Bearer " + prov.value("api_key", std::string())}}}
            };
            std::string specStr = spec.dump();
            uint32_t status = 0;
            int32_t streamed = 0;
            MemeStudioBytesV2 resp{}, err{};
            if (host.raw()->http_send(host.raw()->host_ctx, specStr.c_str(), nullptr, 0, nullptr, nullptr, nullptr, &status, &streamed, &resp, &err) != 0 || status != 200) {
                std::string e = host.consumeBytesToString(err);
                host.consumeBytesToString(resp);
                throw pk::PluginError(e.empty() ? ("查询模型列表返回 HTTP " + std::to_string(status)) : e);
            }
            auto parsed = Json::parse(host.consumeBytesToString(resp));
            std::vector<std::string> ids;
            for (const auto& it : parsed.value("data", Json::array())) {
                if (it.is_object() && it.contains("id") && it["id"].is_string()) {
                    ids.push_back(it["id"].get<std::string>());
                }
            }
            return Json{{"models", ids}};
        }
        if (toolName == "memestudio_replace") {
            if (!snap.allowReplace) throw pk::PluginError("当前权限策略未开启 memestudio_replace 授权");
            if (!args.value("confirmed", false)) throw pk::PluginError("生图请求必须显式传入 confirmed=true 确认授权");

            std::string srcUtf8 = args.at("source").get<std::string>();
            MemeStudioBytesV2 metaB{}, metaE{};
            bool isAnimated = false;
            int framesEst = 1;
            if (host.raw()->probe_media(host.raw()->host_ctx, srcUtf8.c_str(), &metaB, &metaE) == 0) {
                auto mj = Json::parse(host.consumeBytesToString(metaB));
                isAnimated = mj.value("animated", false);
                framesEst = std::max(1, mj.value("frames", 1));
            } else {
                host.consumeBytesToString(metaE);
            }

            int count = std::clamp(args.value("count", 1), 1, 10);
            int maxFrames = std::clamp(args.value("max_frames", 0), 0, 600);
            if (isAnimated && maxFrames > 0) framesEst = std::min(framesEst, maxFrames);
            int totalCostUnits = count * framesEst;
            ledger.checkCanSpend(totalCostUnits, snap);

            std::string requestedModel = pk::trimAscii(args.value("model", std::string()));
            checkModelOverrideAllowed(requestedModel, snap);

            pk::fs::path runDir = createIsolatedRunFolder(args);
            pk::fs::path outFile = runDir / (isAnimated ? L"output.gif" : L"output.png");

            Json prov = readWorkspaceProvider();
            Json jobPayload = prov;
            jobPayload["source"] = srcUtf8;
            jobPayload["character"] = args.at("character").get<std::string>();
            jobPayload["output"] = pk::wideToUtf8(outFile.wstring());
            jobPayload["instruction"] = args.value("instruction", std::string());
            jobPayload["count"] = count;
            if (maxFrames > 0) jobPayload["max_frames"] = maxFrames;
            if (!requestedModel.empty()) jobPayload["model"] = requestedModel;

            std::string jobStr = jobPayload.dump();
            MemeStudioBytesV2 resBytes{}, errBytes{};
            if (host.raw()->run_core_replace_job(host.raw()->host_ctx, jobStr.c_str(), nullptr, nullptr, nullptr, &resBytes, &errBytes) != 0) {
                throw pk::PluginError(host.consumeBytesToString(errBytes));
            }
            Json resJson = Json::parse(host.consumeBytesToString(resBytes));
            resJson["used_today"] = ledger.recordSpend(totalCostUnits);
            return resJson;
        }
        if (toolName == "memestudio_draw") {
            if (!snap.allowDraw) throw pk::PluginError("当前权限策略未开启 memestudio_draw 授权");
            if (!args.value("confirmed", false)) throw pk::PluginError("生图请求必须显式传入 confirmed=true 确认授权");

            int count = std::clamp(args.value("count", 1), 1, 10);
            ledger.checkCanSpend(count, snap);
            std::string requestedModel = pk::trimAscii(args.value("model", std::string()));
            checkModelOverrideAllowed(requestedModel, snap);

            pk::fs::path runDir = createIsolatedRunFolder(args);
            pk::fs::path outFile = runDir / L"draw.png";
            Json prov = readWorkspaceProvider();

            std::vector<std::wstring> cliArgs{
                L"draw",
                L"--prompt", pk::utf8ToWideStrict(args.at("prompt").get<std::string>()),
                L"--output", outFile.wstring(),
                L"--count", std::to_wstring(count)
            };
            std::string baseUrl = prov.value("base_url", std::string());
            std::string apiKey = prov.value("api_key", std::string());
            std::string model = requestedModel.empty() ? prov.value("model", std::string()) : requestedModel;
            if (!baseUrl.empty()) { cliArgs.push_back(L"--base-url"); cliArgs.push_back(pk::utf8ToWideStrict(baseUrl)); }
            if (!apiKey.empty())  { cliArgs.push_back(L"--api-key");  cliArgs.push_back(pk::utf8ToWideStrict(apiKey)); }
            if (!model.empty())   { cliArgs.push_back(L"--model");    cliArgs.push_back(pk::utf8ToWideStrict(model)); }
            if (args.contains("size") && args["size"].is_string()) {
                cliArgs.push_back(L"--size"); cliArgs.push_back(pk::utf8ToWideStrict(args["size"].get<std::string>()));
            }
            if (args.contains("quality") && args["quality"].is_string()) {
                cliArgs.push_back(L"--quality"); cliArgs.push_back(pk::utf8ToWideStrict(args["quality"].get<std::string>()));
            }

            Json res = runSiblingCliSubcommand(cliArgs, runDir);
            res["used_today"] = ledger.recordSpend(count);
            return res;
        }
        if (toolName == "memestudio_retouch") {
            if (!snap.allowRetouch) throw pk::PluginError("当前权限策略未开启 memestudio_retouch 授权");
            if (!args.value("confirmed", false)) throw pk::PluginError("修图请求必须显式传入 confirmed=true 确认授权");

            int count = std::clamp(args.value("count", 1), 1, 10);
            ledger.checkCanSpend(count, snap);
            std::string requestedModel = pk::trimAscii(args.value("model", std::string()));
            checkModelOverrideAllowed(requestedModel, snap);

            pk::fs::path runDir = createIsolatedRunFolder(args);
            pk::fs::path outFile = runDir / L"retouch.png";
            Json prov = readWorkspaceProvider();

            std::vector<std::wstring> cliArgs{
                L"retouch",
                L"--source", pk::utf8ToWideStrict(args.at("source").get<std::string>()),
                L"--instruction", pk::utf8ToWideStrict(args.at("instruction").get<std::string>()),
                L"--output", outFile.wstring(),
                L"--count", std::to_wstring(count)
            };
            std::string mode = args.value("mode", std::string("prompt"));
            cliArgs.push_back(L"--mode");
            cliArgs.push_back(pk::utf8ToWideStrict(mode));
            if (mode == "region" && args.contains("region") && args["region"].is_object()) {
                const auto& r = args["region"];
                char rBuf[128]{};
                std::snprintf(rBuf, sizeof(rBuf), "%.4f,%.4f,%.4f,%.4f",
                              r.value("x", 0.0), r.value("y", 0.0), r.value("width", 1.0), r.value("height", 1.0));
                cliArgs.push_back(L"--region");
                cliArgs.push_back(pk::utf8ToWideStrict(rBuf));
            }
            std::string baseUrl = prov.value("base_url", std::string());
            std::string apiKey = prov.value("api_key", std::string());
            std::string model = requestedModel.empty() ? prov.value("model", std::string()) : requestedModel;
            if (!baseUrl.empty()) { cliArgs.push_back(L"--base-url"); cliArgs.push_back(pk::utf8ToWideStrict(baseUrl)); }
            if (!apiKey.empty())  { cliArgs.push_back(L"--api-key");  cliArgs.push_back(pk::utf8ToWideStrict(apiKey)); }
            if (!model.empty())   { cliArgs.push_back(L"--model");    cliArgs.push_back(pk::utf8ToWideStrict(model)); }

            Json res = runSiblingCliSubcommand(cliArgs, runDir);
            res["used_today"] = ledger.recordSpend(count);
            return res;
        }
        throw pk::PluginError("未知的 MCP 工具：" + toolName);
    }

    // Handles a standard MCP JSON-RPC 2.0 request. Returns empty Json for notifications (202 Accepted).
    Json handleMcpJsonRpc(const Json& req, bool& isNotification) {
        isNotification = !req.contains("id") || req["id"].is_null();
        Json id = req.contains("id") ? req["id"] : Json(nullptr);
        std::string method = req.value("method", std::string());
        Json params = req.value("params", Json::object());

        appendCallLog("MCP JSON-RPC: method=" + method);

        if (method == "notifications/initialized" || method.starts_with("notifications/")) {
            isNotification = true;
            return Json{};
        }
        if (method == "initialize") {
            return Json{
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", {
                    {"protocolVersion", kMcpProtocolVersion},
                    {"capabilities", {{"tools", {{"listChanged", false}}}}},
                    {"serverInfo", {{"name", "memestudio-universal-mcp"}, {"version", "2.0.0"}}}
                }}
            };
        }
        if (method == "ping") {
            return Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", Json::object()}};
        }
        if (method == "tools/list") {
            return Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"tools", mcpToolsListJson()}}}};
        }
        if (method == "tools/call") {
            std::string toolName = params.value("name", std::string());
            Json toolArgs = params.value("arguments", Json::object());
            appendCallLog("MCP tools/call: name=" + toolName);
            try {
                Json toolResult = executeToolCall(toolName, toolArgs);
                return Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", {
                        {"content", Json::array({{{"type", "text"}, {"text", toolResult.dump(2)}}})},
                        {"isError", false}
                    }}
                };
            } catch (const std::exception& e) {
                appendCallLog("MCP tools/call 失败 (" + toolName + "): " + e.what());
                return Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", {
                        {"content", Json::array({{{"type", "text"}, {"text", e.what()}}})},
                        {"isError", true}
                    }}
                };
            }
        }
        return Json{
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {{"code", -32601}, {"message", "Method not found: " + method}}}
        };
    }

    static void sendHttpResponse(SOCKET client, int statusCode, std::string_view statusText, std::string_view body) {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << statusCode << " " << statusText << "\r\n"
            << "Content-Type: application/json; charset=utf-8\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n\r\n"
            << body;
        std::string raw = oss.str();
        size_t sent = 0;
        while (sent < raw.size()) {
            int n = send(client, raw.data() + sent, static_cast<int>(raw.size() - sent), 0);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    }

    void handleHttpClient(SOCKET client) {
        DWORD tvMs = 5000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));

        std::string reqBuf;
        char chunk[4096];
        size_t headerEnd = std::string::npos;
        size_t contentLength = 0;

        while (reqBuf.size() < 4 * 1024 * 1024) {
            int n = recv(client, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            reqBuf.append(chunk, static_cast<size_t>(n));
            if (headerEnd == std::string::npos) {
                headerEnd = reqBuf.find("\r\n\r\n");
                if (headerEnd != std::string::npos) {
                    std::string headersLower = toLowerAscii(reqBuf.substr(0, headerEnd));
                    auto clPos = headersLower.find("content-length:");
                    if (clPos != std::string::npos) {
                        auto lineEnd = headersLower.find("\r\n", clPos);
                        std::string val = pk::trimAscii(headersLower.substr(clPos + 15, lineEnd - (clPos + 15)));
                        try { contentLength = static_cast<size_t>(std::stoull(val)); } catch (...) { contentLength = 0; }
                    }
                }
            }
            if (headerEnd != std::string::npos && reqBuf.size() >= headerEnd + 4 + contentLength) {
                break;
            }
        }

        if (headerEnd == std::string::npos) {
            sendHttpResponse(client, 400, "Bad Request", R"({"error":"Malformed HTTP request"})");
            return;
        }

        std::string headerBlock = reqBuf.substr(0, headerEnd);
        std::string body = reqBuf.substr(headerEnd + 4, contentLength);
        auto firstLineEnd = headerBlock.find("\r\n");
        std::string reqLine = (firstLineEnd == std::string::npos) ? headerBlock : headerBlock.substr(0, firstLineEnd);

        std::istringstream rl(reqLine);
        std::string method, target;
        rl >> method >> target;

        if (method == "GET" && target == "/health") {
            sendHttpResponse(client, 200, "OK", Json{
                {"ok", true},
                {"plugin_id", kPluginId},
                {"port", activePort.load(std::memory_order_acquire)}
            }.dump());
            return;
        }

        if (method != "POST" || (target != "/mcp" && target != "/")) {
            sendHttpResponse(client, 404, "Not Found", R"({"error":"Use POST /mcp or GET /health"})");
            return;
        }

        // Verify optional Bearer Token auth
        bool needAuth = false;
        std::string expectedToken;
        {
            std::lock_guard lk(mutex);
            needAuth = policy.requireAuth;
            expectedToken = policy.authToken;
        }
        if (needAuth && !expectedToken.empty()) {
            std::string authHeader;
            std::istringstream hs(headerBlock);
            std::string line;
            std::getline(hs, line); // skip request line
            while (std::getline(hs, line)) {
                auto colon = line.find(':');
                if (colon != std::string::npos && toLowerAscii(pk::trimAscii(line.substr(0, colon))) == "authorization") {
                    authHeader = pk::trimAscii(line.substr(colon + 1));
                    break;
                }
            }
            if (authHeader != ("Bearer " + expectedToken)) {
                sendHttpResponse(client, 401, "Unauthorized", R"({"error":"Invalid or missing Bearer token"})");
                return;
            }
        }

        try {
            Json reqJson = Json::parse(body);
            bool isNotif = false;
            Json respJson = handleMcpJsonRpc(reqJson, isNotif);
            if (isNotif) {
                sendHttpResponse(client, 202, "Accepted", "");
            } else {
                sendHttpResponse(client, 200, "OK", respJson.dump());
            }
        } catch (const std::exception& e) {
            Json errResp{
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32700}, {"message", std::string("Parse error: ") + e.what()}}}
            };
            sendHttpResponse(client, 400, "Bad Request", errResp.dump());
        }
    }

    void startServer() {
        if (serverRunning.load(std::memory_order_acquire)) return;
        if (!wsaReady) throw pk::PluginError("WinSock2 初始化失败");
        if (serverThread.joinable()) serverThread.join();

        uint16_t bindPort = 18288;
        {
            std::lock_guard lk(mutex);
            bindPort = policy.port;
        }

        SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock == INVALID_SOCKET) {
            throw pk::PluginError("创建 MCP 本地监听 Socket 失败");
        }

        BOOL reuse = TRUE;
        setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(bindPort);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

        if (bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
            listen(listenSock, SOMAXCONN) == SOCKET_ERROR) {
            closesocket(listenSock);
            throw pk::PluginError("无法监听 127.0.0.1:" + std::to_string(bindPort) + "（端口可能已被占用）");
        }

        stopRequested.store(false, std::memory_order_release);
        activePort.store(bindPort, std::memory_order_release);
        serverRunning.store(true, std::memory_order_release);
        {
            std::lock_guard lk(mutex);
            writeRuntimeMetaLocked();
        }

        serverThread = std::thread([this, listenSock]() {
            while (!stopRequested.load(std::memory_order_acquire)) {
                fd_set readSet;
                FD_ZERO(&readSet);
                FD_SET(listenSock, &readSet);
                timeval tv{0, 200000}; // 200ms poll for responsive shutdown
                int sel = select(0, &readSet, nullptr, nullptr, &tv);
                if (sel > 0 && FD_ISSET(listenSock, &readSet)) {
                    SOCKET client = accept(listenSock, nullptr, nullptr);
                    if (client != INVALID_SOCKET) {
                        handleHttpClient(client);
                        closesocket(client);
                    }
                }
            }
            closesocket(listenSock);
            serverRunning.store(false, std::memory_order_release);
        });
    }

    void stopServer() noexcept {
        stopRequested.store(true, std::memory_order_release);
        if (serverThread.joinable()) serverThread.join();
        serverRunning.store(false, std::memory_order_release);
    }
};

constexpr UINT_PTR kMcpLogTimerId = 12;

struct UniversalMcpPanel {
    UniversalMcpPlugin* plugin = nullptr;
    HWND hwnd = nullptr;
    HFONT font = nullptr;

    HWND portEdit = nullptr, autoStartChk = nullptr, requireAuthChk = nullptr;
    HWND inspectChk = nullptr, modelsChk = nullptr, switchModelChk = nullptr;
    HWND replaceChk = nullptr, drawChk = nullptr, retouchChk = nullptr;
    HWND maxTaskEdit = nullptr, maxDayEdit = nullptr, endpointLabel = nullptr, statusLabel = nullptr;
    HWND autoRefreshChk = nullptr, logBox = nullptr;
    std::string lastRenderedLogText;

    ~UniversalMcpPanel() {
        if (font) DeleteObject(font);
    }

    enum Ids : int {
        IdPort         = 4301,
        IdAutoStart    = 4302,
        IdRequireAuth  = 4303,
        IdInspect      = 4304,
        IdModels       = 4305,
        IdSwitchModel  = 4306,
        IdReplace      = 4307,
        IdDraw         = 4308,
        IdRetouch      = 4309,
        IdMaxTask      = 4310,
        IdMaxDay       = 4311,
        IdCopyHttp     = 4312,
        IdCopyStdio    = 4313,
        IdAutoRefresh  = 4314,
        IdRefreshLog   = 4315,
        IdLogViewer    = 4316,
        IdStartSrv     = 4317,
        IdStopSrv      = 4318,
        IdSave         = 4319,
        IdClose        = 4320
    };

    void syncLogTimer() {
        if (!hwnd) return;
        if (autoRefreshChk && pk::isButtonChecked(autoRefreshChk)) {
            SetTimer(hwnd, kMcpLogTimerId, 1000, nullptr);
        } else {
            KillTimer(hwnd, kMcpLogTimerId);
        }
    }

    void refreshUi(bool forceLogUpdate = false) {
        bool running = plugin->serverRunning.load(std::memory_order_acquire);
        uint16_t p = plugin->activePort.load(std::memory_order_acquire);
        int used = plugin->ledger.usedToday();
        int cap = 32;
        {
            std::lock_guard lk(plugin->mutex);
            if (p == 0) p = plugin->policy.port;
            cap = plugin->policy.maxPerDay;
        }
        pk::setWindowTextUtf8(endpointLabel, "本地 MCP HTTP 端点：http://127.0.0.1:" + std::to_string(p) + "/mcp");
        std::string st = (running ? "服务状态：运行中 (127.0.0.1 Streamable HTTP + Stdio 桥接)" : "服务状态：已停止") +
                         std::string(" · 今日已用配额 ") + std::to_string(used) + " / " + std::to_string(cap);
        pk::setWindowTextUtf8(statusLabel, st);

        std::string tail = pk::readFileTailLossyUtf8(plugin->logFilePath(), 48 * 1024);
        std::string rendered = tail.empty() ? "（暂无外部 MCP 调用记录）" : tail;
        if (forceLogUpdate || rendered != lastRenderedLogText) {
            lastRenderedLogText = rendered;
            pk::setWindowTextUtf8(logBox, rendered);
            SendMessageW(logBox, EM_SETSEL, 0xFFFF, 0xFFFF);
            SendMessageW(logBox, EM_SCROLLCARET, 0, 0);
        }
    }

    McpBridgePolicy gatherPolicy() const {
        McpBridgePolicy next;
        {
            std::lock_guard lk(plugin->mutex);
            next = plugin->policy;
        }
        next.port             = static_cast<uint16_t>(pk::parseIntField(portEdit, "监听端口", 1024, 65535));
        next.autoStart        = pk::isButtonChecked(autoStartChk);
        next.requireAuth      = pk::isButtonChecked(requireAuthChk);
        next.allowInspect     = pk::isButtonChecked(inspectChk);
        next.allowModels      = pk::isButtonChecked(modelsChk);
        next.allowSwitchModel = pk::isButtonChecked(switchModelChk);
        next.allowReplace     = pk::isButtonChecked(replaceChk);
        next.allowDraw        = pk::isButtonChecked(drawChk);
        next.allowRetouch     = pk::isButtonChecked(retouchChk);
        next.autoRefreshLog   = pk::isButtonChecked(autoRefreshChk);
        next.maxPerTask       = pk::parseIntField(maxTaskEdit, "单任务上限", 1, 10000);
        next.maxPerDay        = pk::parseIntField(maxDayEdit, "每日配额上限", 1, 10000);
        return next;
    }

    static intptr_t MEMESTUDIO_CALL wndProc(void* ctx, void* rawHwnd, uint32_t msg, uintptr_t wp, intptr_t lp) {
        auto* st = static_cast<UniversalMcpPanel*>(ctx);
        HWND w = static_cast<HWND>(rawHwnd);
        if (msg == WM_CREATE) {
            st->hwnd = w;
            pk::PanelBuilder ui(w);
            st->font = pk::createDpiUiFont(ui.dpi().dpi, 14);

            McpBridgePolicy cur;
            {
                std::lock_guard lk(st->plugin->mutex);
                cur = st->plugin->policy;
            }

            st->endpointLabel = ui.label(L"", 16, 14, 688, 22);

            ui.label(L"本地端口：", 16, 46, 78, 20);
            st->portEdit       = ui.edit(IdPort, 96, 42, 74, 26, std::to_string(cur.port), ES_NUMBER);
            st->autoStartChk   = ui.checkbox(L"自动启动 MCP 服务", IdAutoStart, 188, 43, 170, 24, cur.autoStart);
            st->requireAuthChk = ui.checkbox(L"启用 Bearer Token 鉴权", IdRequireAuth, 372, 43, 210, 24, cur.requireAuth);

            st->inspectChk     = ui.checkbox(L"允许 inspect 图像探测", IdInspect, 16, 78, 220, 24, cur.allowInspect);
            st->modelsChk      = ui.checkbox(L"允许 models 模型查询", IdModels, 250, 78, 220, 24, cur.allowModels);
            st->switchModelChk = ui.checkbox(L"允许覆盖模型名", IdSwitchModel, 484, 78, 200, 24, cur.allowSwitchModel);

            st->replaceChk     = ui.checkbox(L"允许 replace 角色替换", IdReplace, 16, 108, 220, 24, cur.allowReplace);
            st->drawChk        = ui.checkbox(L"允许 draw 提示词生图", IdDraw, 250, 108, 220, 24, cur.allowDraw);
            st->retouchChk     = ui.checkbox(L"允许 retouch 图像精修", IdRetouch, 484, 108, 200, 24, cur.allowRetouch);

            ui.label(L"单任务上限：", 16, 146, 96, 20);
            st->maxTaskEdit = ui.edit(IdMaxTask, 114, 142, 68, 26, std::to_string(cur.maxPerTask), ES_NUMBER);
            ui.label(L"每日配额：", 198, 146, 80, 20);
            st->maxDayEdit  = ui.edit(IdMaxDay, 280, 142, 68, 26, std::to_string(cur.maxPerDay), ES_NUMBER);
            ui.button(L"复制 HTTP 配置", IdCopyHttp, 430, 141, 132, 28);
            ui.button(L"复制 Stdio 配置", IdCopyStdio, 570, 141, 134, 28);

            ui.label(L"MCP 调用审计日志：", 16, 184, 200, 20);
            st->autoRefreshChk = ui.checkbox(L"自动刷新日志", IdAutoRefresh, 496, 180, 120, 24, cur.autoRefreshLog);
            ui.button(L"刷新日志", IdRefreshLog, 626, 180, 78, 24);
            st->logBox = ui.multilineEdit(IdLogViewer, 16, 208, 688, 194, "", true);

            st->statusLabel = ui.label(L"", 16, 412, 688, 22);
            ui.button(L"启动服务", IdStartSrv, 16, 442, 100, 32);
            ui.button(L"停止服务", IdStopSrv, 124, 442, 100, 32);
            ui.button(L"保存设置", IdSave, 514, 442, 98, 32, true);
            ui.button(L"关闭", IdClose, 620, 442, 84, 32);

            ui.applyFont(st->font);
            st->refreshUi(true);
            st->syncLogTimer();
            return 0;
        }
        if (msg == WM_TIMER && wp == kMcpLogTimerId) {
            st->refreshUi(false);
            return 0;
        }
        if (msg == WM_COMMAND) {
            int id = LOWORD(wp);
            if (id == IdAutoRefresh) {
                bool on = pk::isButtonChecked(st->autoRefreshChk);
                {
                    std::lock_guard lk(st->plugin->mutex);
                    st->plugin->policy.autoRefreshLog = on;
                }
                st->syncLogTimer();
                if (on) st->refreshUi(false);
                return 0;
            }
            if (id == IdRefreshLog) { st->refreshUi(true); return 0; }
            if (id == IdCopyHttp || id == IdCopyStdio) {
                Json cfg = st->plugin->buildClientConfigJson();
                std::string text = (id == IdCopyHttp ? cfg["http_config"] : cfg["stdio_config"]).dump(2);
                if (copyUtf8ToClipboard(w, text)) {
                    pk::showPanelInfo(w, std::string("已将标准 MCP ") + (id == IdCopyHttp ? "HTTP" : "Stdio") +
                                         " 客户端配置复制到剪贴板，可直接粘贴到目标 Agent 的 MCP 配置文件。", L"已复制配置");
                }
                return 0;
            }
            if (id == IdStartSrv) {
                try {
                    st->plugin->savePolicyToDisk(st->gatherPolicy());
                    st->plugin->stopServer();
                    st->plugin->startServer();
                    st->plugin->appendCallLog("手动启动 MCP 本地服务端");
                    st->refreshUi(true);
                } catch (const std::exception& e) {
                    pk::showPanelError(w, e.what(), L"启动 MCP 服务");
                }
                return 0;
            }
            if (id == IdStopSrv) {
                st->plugin->stopServer();
                st->plugin->appendCallLog("手动停止 MCP 本地服务端");
                st->refreshUi(true);
                return 0;
            }
            if (id == IdSave) {
                try {
                    auto next = st->gatherPolicy();
                    bool portChanged = false;
                    {
                        std::lock_guard lk(st->plugin->mutex);
                        portChanged = (next.port != st->plugin->policy.port);
                    }
                    bool wasRunning = st->plugin->serverRunning.load(std::memory_order_acquire);
                    st->plugin->savePolicyToDisk(next);
                    if (wasRunning && portChanged) {
                        st->plugin->stopServer();
                        st->plugin->startServer();
                    }
                    DestroyWindow(w);
                } catch (const std::exception& e) {
                    pk::showPanelError(w, e.what(), L"保存设置");
                }
                return 0;
            }
            if (id == IdClose || id == IDCANCEL) {
                DestroyWindow(w);
                return 0;
            }
        }
        if (msg == WM_CLOSE) {
            DestroyWindow(w);
            return 0;
        }
        return DefWindowProcW(w, msg, wp, lp);
    }

    static void MEMESTUDIO_CALL onDestroy(void* ctx) { delete static_cast<UniversalMcpPanel*>(ctx); }
};

int32_t MEMESTUDIO_CALL abiCreate(const MemeStudioHostV2* host, void** outInst, MemeStudioBytesV2* outErr) {
    if (!host || !outInst || host->abi_version != MEMESTUDIO_PLUGIN_ABI_V2) return -1;
    try {
        *outInst = new UniversalMcpPlugin(host);
        return 0;
    } catch (const std::exception& e) {
        pk::HostClient(host, kPluginId).writeOutBytes(outErr, e.what());
        return -1;
    }
}

void MEMESTUDIO_CALL abiDestroy(void* inst) { delete static_cast<UniversalMcpPlugin*>(inst); }

int32_t MEMESTUDIO_CALL abiInvokeCommand(
    void* rawInst, const char* commandId, const char* argsJson, void* ownerHwnd,
    MemeStudioCancelTokenV2*, MemeStudioBytesV2* outResult, MemeStudioBytesV2* outErr) {
    auto* self = static_cast<UniversalMcpPlugin*>(rawInst);
    if (!self || !commandId) return -1;
    try {
        std::string cmd(commandId);
        Json args = (argsJson && argsJson[0]) ? Json::parse(argsJson) : Json::object();

        if (cmd == MEMESTUDIO_CMD_UI_SCHEMA) {
            self->host.writeOutBytes(outResult, UniversalMcpPlugin::declarativeUiSchema().dump());
            return 0;
        }
        if (cmd == "open-panel") {
            auto* pctx = new UniversalMcpPanel{self};
            if (self->host.raw()->open_panel(
                    self->host.raw()->host_ctx, "universal-mcp", ownerHwnd,
                    720, 496, "通用 MCP 调用配置",
                    UniversalMcpPanel::wndProc, pctx, UniversalMcpPanel::onDestroy) != 0) {
                delete pctx;
                throw pk::PluginError("无法打开通用 MCP 配置面板");
            }
            self->host.writeOutBytes(outResult, R"({"opened":true})");
            return 0;
        }
        if (cmd == "configure") {
            McpBridgePolicy merged;
            {
                std::lock_guard lk(self->mutex);
                merged = self->policyFromJson(args, self->policy);
            }
            self->savePolicyToDisk(merged);
            self->host.writeOutBytes(outResult, self->statusJson().dump());
            return 0;
        }
        if (cmd == "status") {
            self->host.writeOutBytes(outResult, self->statusJson().dump());
            return 0;
        }
        if (cmd == "start-server") {
            self->stopServer();
            self->startServer();
            self->host.writeOutBytes(outResult, self->statusJson().dump());
            return 0;
        }
        if (cmd == "stop-server") {
            self->stopServer();
            self->host.writeOutBytes(outResult, self->statusJson().dump());
            return 0;
        }
        if (cmd == "get-client-config") {
            self->host.writeOutBytes(outResult, self->buildClientConfigJson().dump());
            return 0;
        }
        if (cmd == "read-log") {
            std::string tail = pk::readFileTailLossyUtf8(self->logFilePath(), 24 * 1024);
            self->host.writeOutBytes(outResult, Json{{"log", tail}}.dump());
            return 0;
        }
        if (cmd == "mcp-rpc") {
            bool isNotif = false;
            Json resp = self->handleMcpJsonRpc(args, isNotif);
            if (isNotif) {
                self->host.writeOutBytes(outResult, R"({"accepted":true})");
            } else {
                self->host.writeOutBytes(outResult, resp.dump());
            }
            return 0;
        }
        throw pk::PluginError("未知的通用 MCP 插件命令：" + cmd);
    } catch (const std::exception& e) {
        self->host.writeOutBytes(outErr, e.what());
        return -1;
    }
}

const MemeStudioPluginV2 kDescriptor{
    sizeof(MemeStudioPluginV2),
    MEMESTUDIO_PLUGIN_ABI_V2,
    kPluginId,
    abiCreate,
    abiDestroy,
    abiInvokeCommand,
    nullptr,
    nullptr,
    nullptr
};

} // namespace

extern "C" MEMESTUDIO_EXPORT const MemeStudioPluginV2* MEMESTUDIO_CALL MemeStudioGetPluginV2(void) {
    return &kDescriptor;
}
