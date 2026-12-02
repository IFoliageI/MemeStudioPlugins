#include "memestudio_plugin_kit.hpp"
#include "../vendor/nlohmann/json.hpp"
#include <sddl.h>
#include <algorithm>
#include <atomic>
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

constexpr const char* kPluginId = "memestudio.universal-skill";
constexpr const wchar_t* kDefaultPipeName = L"\\\\.\\pipe\\MemeStudio.UniversalSkill.v1";

struct SkillBridgePolicy {
    bool autoStart = true;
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

std::wstring buildCurrentUserPipeSddl() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        throw pk::PluginError("无法读取当前进程访问令牌");
    }
    struct TokenGuard { HANDLE h; ~TokenGuard() { CloseHandle(h); } } tg{token};

    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) throw pk::PluginError("查询当前用户 SID 长度失败");
    std::vector<uint8_t> userBuf(needed);
    if (!GetTokenInformation(token, TokenUser, userBuf.data(), needed, &needed)) {
        throw pk::PluginError("读取当前用户 SID 失败");
    }

    auto* tokenUser = reinterpret_cast<TOKEN_USER*>(userBuf.data());
    LPWSTR sidStr = nullptr;
    if (!ConvertSidToStringSidW(tokenUser->User.Sid, &sidStr) || !sidStr) {
        throw pk::PluginError("格式化用户 SID 失败");
    }
    std::wstring sddl = L"D:P(A;;GRGW;;;" + std::wstring(sidStr) + L")";
    LocalFree(sidStr);
    return sddl;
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

class SelfHealingQuotaLedger {
    pk::fs::path ledgerPath_;
    mutable std::mutex mutex_;
public:
    explicit SelfHealingQuotaLedger(pk::fs::path path) : ledgerPath_(std::move(path)) {}

    int usedToday() const {
        std::lock_guard lock(mutex_);
        return readCountUnlocked(currentUtcDateIso());
    }

    void checkCanSpend(int count, const SkillBridgePolicy& policy) const {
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

struct UniversalSkillPlugin {
    pk::HostClient host;
    mutable std::mutex mutex;
    mutable std::mutex logMutex;
    SkillBridgePolicy policy;
    std::wstring pipeName = kDefaultPipeName;
    SelfHealingQuotaLedger ledger;

    HANDLE stopEvent = nullptr;
    std::thread serverThread;
    std::atomic_bool serverRunning{false};

    explicit UniversalSkillPlugin(const MemeStudioHostV2* h)
        : host(h, kPluginId),
          ledger(host.dataDir() / L"quota_ledger.json") {
        stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        loadPolicyFromDisk();
        if (policy.autoStart) {
            try {
                startServer();
                if (serverRunning.load(std::memory_order_acquire)) {
                    appendCallLog("通用 Skill 本地命名管道服务已自动启动");
                }
            } catch (...) {}
        }
    }

    ~UniversalSkillPlugin() {
        stopServer();
        if (stopEvent) {
            CloseHandle(stopEvent);
            stopEvent = nullptr;
        }
    }

    pk::fs::path policyPath() const { return host.dataDir() / L"policy.json"; }
    pk::fs::path logFilePath() const { return host.dataDir() / L"skill-calls.log"; }
    pk::fs::path bundledSkillDir() const { return currentModuleDir() / L"resources" / L"skill"; }

    static Json declarativeUiSchema() {
        return Json{
            {"schema_version", 1},
            {"plugin_id", kPluginId},
            {"title", "通用 Skill 调用配置"},
            {"submit_command", "configure"},
            {"sections", Json::array({
                {{"id", "auto_start"}, {"type", "bool"}, {"label", "启用插件时自动开启命名管道服务"}, {"default", true}},
                {{"id", "allow_inspect"}, {"type", "bool"}, {"label", "允许 inspect 图片/GIF 元数据探测"}, {"default", true}},
                {{"id", "allow_models"}, {"type", "bool"}, {"label", "允许 models 模型列表查询"}, {"default", true}},
                {{"id", "allow_replace"}, {"type", "bool"}, {"label", "允许 replace 角色替换生成"}, {"default", false}},
                {{"id", "allow_draw"}, {"type", "bool"}, {"label", "允许 draw 提示词文生图"}, {"default", false}},
                {{"id", "allow_retouch"}, {"type", "bool"}, {"label", "允许 retouch 提示词/局部修图"}, {"default", false}},
                {{"id", "allow_switch_model"}, {"type", "bool"}, {"label", "允许外部调用覆盖模型名称"}, {"default", false}},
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

    static Json policyToJson(const SkillBridgePolicy& p) {
        return Json{
            {"auto_start", p.autoStart},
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

    static SkillBridgePolicy policyFromJson(const Json& j) {
        SkillBridgePolicy p;
        p.autoStart        = j.value("auto_start", true);
        p.allowInspect     = j.value("allow_inspect", true);
        p.allowModels      = j.value("allow_models", true);
        p.allowReplace     = j.value("allow_replace", false);
        p.allowDraw        = j.value("allow_draw", false);
        p.allowRetouch     = j.value("allow_retouch", false);
        p.allowSwitchModel = j.value("allow_switch_model", false);
        p.autoRefreshLog   = j.value("auto_refresh_log", true);
        p.maxPerTask       = std::clamp(j.value("max_per_task", 8), 1, 10000);
        p.maxPerDay        = std::clamp(j.value("max_per_day", 32), 1, 10000);
        if (j.contains("allowed_models") && j["allowed_models"].is_array()) {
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
            policy = policyFromJson(Json::parse(raw.begin(), raw.end()));
        } catch (...) {}
    }

    void savePolicyToDisk(const SkillBridgePolicy& next) {
        std::string dumped = policyToJson(next).dump(2);
        pk::writeFileAtomic(policyPath(), std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(dumped.data()), dumped.size()));
        std::lock_guard lock(mutex);
        policy = next;
    }

    Json statusJson() const {
        SkillBridgePolicy snap;
        {
            std::lock_guard lock(mutex);
            snap = policy;
        }
        return Json{
            {"plugin_id", kPluginId},
            {"running", serverRunning.load(std::memory_order_acquire)},
            {"pipe_name", pk::wideToUtf8(pipeName)},
            {"bundled_skill_dir", pk::wideToUtf8(bundledSkillDir().wstring())},
            {"policy", policyToJson(snap)},
            {"used_today", ledger.usedToday()},
            {"utc_date", currentUtcDateIso()}
        };
    }

    Json exportSkillPackage(const pk::fs::path& targetDir) const {
        if (targetDir.empty()) {
            throw pk::PluginError("请指定有效的 Skill 导出目标目录");
        }
        pk::fs::path srcDir = bundledSkillDir();
        if (!pk::fs::is_directory(srcDir)) {
            throw pk::PluginError("未找到内置标准 Skill 模板目录：" + pk::wideToUtf8(srcDir.wstring()));
        }
        pk::fs::create_directories(targetDir);
        std::error_code ec;
        pk::fs::copy(srcDir, targetDir, pk::fs::copy_options::recursive | pk::fs::copy_options::overwrite_existing, ec);
        if (ec) {
            throw pk::PluginError("导出 Skill 包失败：" + ec.message());
        }
        appendCallLog("已导出标准 Skill 包至：" + pk::wideToUtf8(targetDir.wstring()));
        return Json{
            {"exported", true},
            {"target_directory", pk::wideToUtf8(targetDir.wstring())},
            {"skill_md", pk::wideToUtf8((targetDir / L"SKILL.md").wstring())},
            {"bridge_script", pk::wideToUtf8((targetDir / L"scripts" / L"memestudio-skill.mjs").wstring())}
        };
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

    void checkModelOverrideAllowed(const std::string& requestedModel, const SkillBridgePolicy& snap) const {
        if (requestedModel.empty()) return;
        if (!snap.allowSwitchModel) {
            throw pk::PluginError("当前权限策略禁止外部调用覆盖模型名称");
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
        pk::fs::path runDir = outParent / (L"skill-run-" + pk::utf8ToWideStrict(pk::randomHex(6)));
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

    Json handleRpcRequest(const Json& req) {
        std::string op = req.at("operation").get<std::string>();
        Json args = req.value("arguments", Json::object());
        appendCallLog("RPC 请求: operation=" + op);

        SkillBridgePolicy snap;
        {
            std::lock_guard lock(mutex);
            snap = policy;
        }

        if (op == "status") {
            return statusJson();
        }

        if (op == "inspect") {
            if (!snap.allowInspect) {
                throw pk::PluginError("当前权限策略未允许 inspect 图像检查操作");
            }
            std::string pathUtf8 = args.at("path").get<std::string>();
            MemeStudioBytesV2 metaBytes{}, errBytes{};
            if (host.raw()->probe_media(host.raw()->host_ctx, pathUtf8.c_str(), &metaBytes, &errBytes) != 0) {
                throw pk::PluginError(host.consumeBytesToString(errBytes));
            }
            return Json::parse(host.consumeBytesToString(metaBytes));
        }

        if (op == "models") {
            if (!snap.allowModels) {
                throw pk::PluginError("当前权限策略未开启 models 模型查询授权");
            }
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

        if (op == "replace") {
            if (!snap.allowReplace) {
                throw pk::PluginError("当前权限策略未开启图像角色替换 (replace) 授权");
            }
            if (!args.value("confirmed", false)) {
                throw pk::PluginError("生图请求必须显式传入 confirmed=true 确认授权");
            }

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
            if (args.contains("styles")) jobPayload["styles"] = args["styles"];
            if (args.contains("crop")) jobPayload["crop"] = args["crop"];
            if (maxFrames > 0) jobPayload["max_frames"] = maxFrames;
            if (!requestedModel.empty()) jobPayload["model"] = requestedModel;

            std::string jobStr = jobPayload.dump();
            MemeStudioBytesV2 resBytes{}, errBytes{};
            if (host.raw()->run_core_replace_job(host.raw()->host_ctx, jobStr.c_str(), nullptr, nullptr, nullptr, &resBytes, &errBytes) != 0) {
                throw pk::PluginError(host.consumeBytesToString(errBytes));
            }
            Json resJson = Json::parse(host.consumeBytesToString(resBytes));
            int usedNow = ledger.recordSpend(totalCostUnits);
            resJson["used_today"] = usedNow;
            appendCallLog("replace 成功，今日已用配额=" + std::to_string(usedNow));
            return resJson;
        }

        if (op == "draw") {
            if (!snap.allowDraw) {
                throw pk::PluginError("当前权限策略未开启提示词生图 (draw) 授权");
            }
            if (!args.value("confirmed", false)) {
                throw pk::PluginError("生图请求必须显式传入 confirmed=true 确认授权");
            }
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
            if (args.contains("styles") && args["styles"].is_array()) {
                for (const auto& sp : args["styles"]) {
                    if (sp.is_string()) { cliArgs.push_back(L"--style"); cliArgs.push_back(pk::utf8ToWideStrict(sp.get<std::string>())); }
                }
            }

            Json res = runSiblingCliSubcommand(cliArgs, runDir);
            int usedNow = ledger.recordSpend(count);
            res["used_today"] = usedNow;
            appendCallLog("draw 成功，今日已用配额=" + std::to_string(usedNow));
            return res;
        }

        if (op == "retouch") {
            if (!snap.allowRetouch) {
                throw pk::PluginError("当前权限策略未开启图像精修 (retouch) 授权");
            }
            if (!args.value("confirmed", false)) {
                throw pk::PluginError("修图请求必须显式传入 confirmed=true 确认授权");
            }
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
            int usedNow = ledger.recordSpend(count);
            res["used_today"] = usedNow;
            appendCallLog("retouch 成功，今日已用配额=" + std::to_string(usedNow));
            return res;
        }

        throw pk::PluginError("不支持的通用 Skill 操作：" + op);
    }

    void startServer() {
        if (serverRunning.load(std::memory_order_acquire)) return;
        if (serverThread.joinable()) serverThread.join();
        ResetEvent(stopEvent);

        std::wstring sddl = buildCurrentUserPipeSddl();
        serverRunning.store(true, std::memory_order_release);

        serverThread = std::thread([this, sddl = std::move(sddl)]() {
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
                serverRunning.store(false, std::memory_order_release);
                return;
            }
            SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd, FALSE};

            while (WaitForSingleObject(stopEvent, 0) != WAIT_OBJECT_0) {
                HANDLE pipe = CreateNamedPipeW(
                    pipeName.c_str(),
                    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                    4, 64 * 1024, 64 * 1024, 0, &sa);
                if (pipe == INVALID_HANDLE_VALUE) {
                    Sleep(200);
                    continue;
                }

                HANDLE connEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                OVERLAPPED ov{};
                ov.hEvent = connEvent;
                BOOL connected = ConnectNamedPipe(pipe, &ov);
                DWORD err = GetLastError();
                if (!connected && err == ERROR_IO_PENDING) {
                    HANDLE waits[2] = {stopEvent, connEvent};
                    DWORD wrc = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    if (wrc == WAIT_OBJECT_0) {
                        CancelIoEx(pipe, &ov);
                        CloseHandle(connEvent);
                        CloseHandle(pipe);
                        break;
                    }
                    DWORD dummy = 0;
                    connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE);
                } else if (!connected && err == ERROR_PIPE_CONNECTED) {
                    connected = TRUE;
                }
                CloseHandle(connEvent);

                if (connected) {
                    std::string reqLine;
                    char buf[4096];
                    DWORD readBytes = 0;
                    while (ReadFile(pipe, buf, sizeof(buf), &readBytes, nullptr) && readBytes > 0) {
                        reqLine.append(buf, readBytes);
                        if (reqLine.find('\n') != std::string::npos || reqLine.size() > 1024 * 1024) break;
                    }

                    Json resp;
                    try {
                        auto trimmed = pk::trimAscii(reqLine);
                        Json req = Json::parse(trimmed);
                        resp = Json{{"ok", true}, {"result", handleRpcRequest(req)}};
                    } catch (const std::exception& e) {
                        appendCallLog(std::string("RPC 错误: ") + e.what());
                        resp = Json{{"ok", false}, {"error", e.what()}};
                    }

                    std::string out = resp.dump() + "\n";
                    DWORD written = 0;
                    WriteFile(pipe, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
                    FlushFileBuffers(pipe);
                    DisconnectNamedPipe(pipe);
                }
                CloseHandle(pipe);
            }

            LocalFree(sd);
            serverRunning.store(false, std::memory_order_release);
        });
    }

    void stopServer() noexcept {
        if (stopEvent) SetEvent(stopEvent);
        if (serverThread.joinable()) serverThread.join();
        serverRunning.store(false, std::memory_order_release);
    }
};

constexpr UINT_PTR kSkillLogTimerId = 11;

struct UniversalSkillPanel {
    UniversalSkillPlugin* plugin = nullptr;
    HWND hwnd = nullptr;
    HFONT font = nullptr;

    HWND autoStartChk = nullptr, inspectChk = nullptr, modelsChk = nullptr;
    HWND replaceChk = nullptr, drawChk = nullptr, retouchChk = nullptr, switchModelChk = nullptr;
    HWND maxTaskEdit = nullptr, maxDayEdit = nullptr, pipeLabel = nullptr, statusLabel = nullptr;
    HWND autoRefreshChk = nullptr, logBox = nullptr;
    std::string lastRenderedLogText;

    ~UniversalSkillPanel() {
        if (font) DeleteObject(font);
    }

    enum Ids : int {
        IdAutoStart    = 4201,
        IdInspect      = 4202,
        IdModels       = 4203,
        IdReplace      = 4204,
        IdDraw         = 4205,
        IdRetouch      = 4206,
        IdSwitchModel  = 4207,
        IdMaxTask      = 4208,
        IdMaxDay       = 4209,
        IdAutoRefresh  = 4210,
        IdRefreshLog   = 4211,
        IdLogViewer    = 4212,
        IdExportSkill  = 4213,
        IdStartSrv     = 4214,
        IdStopSrv      = 4215,
        IdSave         = 4216,
        IdClose        = 4217
    };

    void syncLogTimer() {
        if (!hwnd) return;
        if (autoRefreshChk && pk::isButtonChecked(autoRefreshChk)) {
            SetTimer(hwnd, kSkillLogTimerId, 1000, nullptr);
        } else {
            KillTimer(hwnd, kSkillLogTimerId);
        }
    }

    void refreshUi(bool forceLogUpdate = false) {
        bool running = plugin->serverRunning.load(std::memory_order_acquire);
        int used = plugin->ledger.usedToday();
        int cap = 32;
        {
            std::lock_guard lk(plugin->mutex);
            cap = plugin->policy.maxPerDay;
        }
        std::string st = (running ? "服务状态：运行中 (同账户 SDDL 保护)" : "服务状态：已停止") +
                         std::string(" · 今日已用配额 ") + std::to_string(used) + " / " + std::to_string(cap);
        pk::setWindowTextUtf8(statusLabel, st);

        std::string tail = pk::readFileTailLossyUtf8(plugin->logFilePath(), 48 * 1024);
        std::string rendered = tail.empty() ? "（暂无外部 Skill 调用记录）" : tail;
        if (forceLogUpdate || rendered != lastRenderedLogText) {
            lastRenderedLogText = rendered;
            pk::setWindowTextUtf8(logBox, rendered);
            SendMessageW(logBox, EM_SETSEL, 0xFFFF, 0xFFFF);
            SendMessageW(logBox, EM_SCROLLCARET, 0, 0);
        }
    }

    SkillBridgePolicy gatherPolicy() const {
        SkillBridgePolicy next;
        {
            std::lock_guard lk(plugin->mutex);
            next = plugin->policy;
        }
        next.autoStart        = pk::isButtonChecked(autoStartChk);
        next.allowInspect     = pk::isButtonChecked(inspectChk);
        next.allowModels      = pk::isButtonChecked(modelsChk);
        next.allowReplace     = pk::isButtonChecked(replaceChk);
        next.allowDraw        = pk::isButtonChecked(drawChk);
        next.allowRetouch     = pk::isButtonChecked(retouchChk);
        next.allowSwitchModel = pk::isButtonChecked(switchModelChk);
        next.autoRefreshLog   = pk::isButtonChecked(autoRefreshChk);
        next.maxPerTask       = pk::parseIntField(maxTaskEdit, "单任务上限", 1, 10000);
        next.maxPerDay        = pk::parseIntField(maxDayEdit, "每日配额上限", 1, 10000);
        return next;
    }

    static intptr_t MEMESTUDIO_CALL wndProc(void* ctx, void* rawHwnd, uint32_t msg, uintptr_t wp, intptr_t lp) {
        auto* st = static_cast<UniversalSkillPanel*>(ctx);
        HWND w = static_cast<HWND>(rawHwnd);
        if (msg == WM_CREATE) {
            st->hwnd = w;
            pk::PanelBuilder ui(w);
            st->font = pk::createDpiUiFont(ui.dpi().dpi, 14);

            SkillBridgePolicy cur;
            {
                std::lock_guard lk(st->plugin->mutex);
                cur = st->plugin->policy;
            }

            std::wstring pipeText = pk::utf8ToWideLossy("本地命名管道：" + pk::wideToUtf8(st->plugin->pipeName));
            st->pipeLabel = ui.label(pipeText.c_str(), 16, 14, 688, 22);

            st->autoStartChk   = ui.checkbox(L"启用插件时自动启动命名管道服务", IdAutoStart, 16, 42, 320, 24, cur.autoStart);
            st->inspectChk     = ui.checkbox(L"允许 inspect 元数据探测", IdInspect, 16, 72, 220, 24, cur.allowInspect);
            st->modelsChk      = ui.checkbox(L"允许 models 模型查询", IdModels, 250, 72, 220, 24, cur.allowModels);
            st->switchModelChk = ui.checkbox(L"允许覆盖模型名", IdSwitchModel, 484, 72, 200, 24, cur.allowSwitchModel);

            st->replaceChk     = ui.checkbox(L"允许 replace 角色替换", IdReplace, 16, 102, 220, 24, cur.allowReplace);
            st->drawChk        = ui.checkbox(L"允许 draw 提示词生图", IdDraw, 250, 102, 220, 24, cur.allowDraw);
            st->retouchChk     = ui.checkbox(L"允许 retouch 图像精修", IdRetouch, 484, 102, 200, 24, cur.allowRetouch);

            ui.label(L"单任务上限：", 16, 140, 96, 20);
            st->maxTaskEdit = ui.edit(IdMaxTask, 114, 136, 76, 26, std::to_string(cur.maxPerTask), ES_NUMBER);
            ui.label(L"每日配额上限：", 214, 140, 110, 20);
            st->maxDayEdit  = ui.edit(IdMaxDay, 326, 136, 76, 26, std::to_string(cur.maxPerDay), ES_NUMBER);
            ui.button(L"导出 Skill 目录…", IdExportSkill, 548, 135, 156, 28);

            ui.label(L"Skill 调用审计日志：", 16, 178, 200, 20);
            st->autoRefreshChk = ui.checkbox(L"自动刷新日志", IdAutoRefresh, 496, 174, 120, 24, cur.autoRefreshLog);
            ui.button(L"刷新日志", IdRefreshLog, 626, 174, 78, 24);
            st->logBox = ui.multilineEdit(IdLogViewer, 16, 202, 688, 194, "", true);

            st->statusLabel = ui.label(L"", 16, 406, 688, 22);
            ui.button(L"启动服务", IdStartSrv, 16, 436, 100, 32);
            ui.button(L"停止服务", IdStopSrv, 124, 436, 100, 32);
            ui.button(L"保存设置", IdSave, 514, 436, 98, 32, true);
            ui.button(L"关闭", IdClose, 620, 436, 84, 32);

            ui.applyFont(st->font);
            st->refreshUi(true);
            st->syncLogTimer();
            return 0;
        }
        if (msg == WM_TIMER && wp == kSkillLogTimerId) {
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
            if (id == IdExportSkill) {
                try {
                    if (auto dir = pk::pickSinglePath(w, false, true, L"选择导出标准 SKILL.md 技能包的目标文件夹")) {
                        Json rep = st->plugin->exportSkillPackage(*dir);
                        st->refreshUi(true);
                        pk::showPanelInfo(w, "已导出标准 Agent Skill 包至：\n" + rep.at("target_directory").get<std::string>() +
                                             "\n\n包含 SKILL.md、scripts/memestudio-skill.mjs 与 references/api.md。", L"导出成功");
                    }
                } catch (const std::exception& e) {
                    pk::showPanelError(w, e.what(), L"导出 Skill 包");
                }
                return 0;
            }
            if (id == IdStartSrv) {
                try {
                    st->plugin->startServer();
                    st->plugin->appendCallLog("手动启动通用 Skill 命名管道服务");
                    st->refreshUi(true);
                } catch (const std::exception& e) {
                    pk::showPanelError(w, e.what(), L"启动服务");
                }
                return 0;
            }
            if (id == IdStopSrv) {
                st->plugin->stopServer();
                st->plugin->appendCallLog("手动停止通用 Skill 命名管道服务");
                st->refreshUi(true);
                return 0;
            }
            if (id == IdSave) {
                try {
                    st->plugin->savePolicyToDisk(st->gatherPolicy());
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

    static void MEMESTUDIO_CALL onDestroy(void* ctx) { delete static_cast<UniversalSkillPanel*>(ctx); }
};

int32_t MEMESTUDIO_CALL abiCreate(const MemeStudioHostV2* host, void** outInst, MemeStudioBytesV2* outErr) {
    if (!host || !outInst || host->abi_version != MEMESTUDIO_PLUGIN_ABI_V2) return -1;
    try {
        *outInst = new UniversalSkillPlugin(host);
        return 0;
    } catch (const std::exception& e) {
        pk::HostClient(host, kPluginId).writeOutBytes(outErr, e.what());
        return -1;
    }
}

void MEMESTUDIO_CALL abiDestroy(void* inst) { delete static_cast<UniversalSkillPlugin*>(inst); }

int32_t MEMESTUDIO_CALL abiInvokeCommand(
    void* rawInst, const char* commandId, const char* argsJson, void* ownerHwnd,
    MemeStudioCancelTokenV2*, MemeStudioBytesV2* outResult, MemeStudioBytesV2* outErr) {
    auto* self = static_cast<UniversalSkillPlugin*>(rawInst);
    if (!self || !commandId) return -1;
    try {
        std::string cmd(commandId);
        Json args = (argsJson && argsJson[0]) ? Json::parse(argsJson) : Json::object();

        if (cmd == MEMESTUDIO_CMD_UI_SCHEMA) {
            self->host.writeOutBytes(outResult, UniversalSkillPlugin::declarativeUiSchema().dump());
            return 0;
        }
        if (cmd == "open-panel") {
            auto* pctx = new UniversalSkillPanel{self};
            if (self->host.raw()->open_panel(
                    self->host.raw()->host_ctx, "universal-skill", ownerHwnd,
                    720, 488, "通用 Skill 调用配置",
                    UniversalSkillPanel::wndProc, pctx, UniversalSkillPanel::onDestroy) != 0) {
                delete pctx;
                throw pk::PluginError("无法打开通用 Skill 配置面板");
            }
            self->host.writeOutBytes(outResult, R"({"opened":true})");
            return 0;
        }
        if (cmd == "configure") {
            SkillBridgePolicy merged;
            {
                std::lock_guard lk(self->mutex);
                Json curJ = UniversalSkillPlugin::policyToJson(self->policy);
                for (auto it = args.begin(); it != args.end(); ++it) curJ[it.key()] = it.value();
                merged = UniversalSkillPlugin::policyFromJson(curJ);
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
            self->startServer();
            self->host.writeOutBytes(outResult, self->statusJson().dump());
            return 0;
        }
        if (cmd == "stop-server") {
            self->stopServer();
            self->host.writeOutBytes(outResult, self->statusJson().dump());
            return 0;
        }
        if (cmd == "export-skill") {
            std::string targetUtf8 = pk::trimAscii(args.at("target_directory").get<std::string>());
            Json rep = self->exportSkillPackage(pk::utf8ToWideStrict(targetUtf8));
            self->host.writeOutBytes(outResult, rep.dump());
            return 0;
        }
        if (cmd == "read-log") {
            std::string tail = pk::readFileTailLossyUtf8(self->logFilePath(), 24 * 1024);
            self->host.writeOutBytes(outResult, Json{{"log", tail}}.dump());
            return 0;
        }
        if (cmd == "rpc") {
            Json res = self->handleRpcRequest(args);
            self->host.writeOutBytes(outResult, res.dump());
            return 0;
        }
        throw pk::PluginError("未知的通用 Skill 插件命令：" + cmd);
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
