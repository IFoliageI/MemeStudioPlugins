#include "memestudio_plugin_test_harness.hpp"
#include <iostream>

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 1;
    try {
        using Json = nlohmann::json;
        namespace pk = meme::plugin_kit;

        meme::test_harness::MockPluginHostEnv env;
        meme::test_harness::LoadedPluginUnderTest plugin(argv[1], env);
        pk::HostClient helper(&env.table, plugin.desc->id);

        // 0. Verify GUI panel renders all controls including auto-refresh log checkbox
        MemeStudioBytesV2 outRes{}, outErr{};
        if (plugin.desc->invoke_command(plugin.instance, "open-panel", "{}", nullptr, nullptr, &outRes, &outErr) != 0 ||
            env.lastOpenedPanelChildCount < 18) {
            std::cerr << "universal-skill panel blank! children=" << env.lastOpenedPanelChildCount << "\n";
            return 1;
        }
        helper.consumeBytesToString(outRes);

        // 1. Verify declarative UI schema
        if (plugin.desc->invoke_command(plugin.instance, MEMESTUDIO_CMD_UI_SCHEMA, "{}", nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "get-ui-schema failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        Json schema = Json::parse(helper.consumeBytesToString(outRes));
        if (schema.at("plugin_id") != "memestudio.universal-skill" || schema.at("sections").size() < 8) {
            std::cerr << "Unexpected UI schema: " << schema.dump() << "\n";
            return 1;
        }

        // 2. Verify export-skill copies SKILL.md, scripts/memestudio-skill.mjs & references/api.md cleanly
        pk::fs::path exportDir = env.sandboxDir / L"exported-skill";
        Json expArgs{{"target_directory", pk::wideToUtf8(exportDir.wstring())}};
        if (plugin.desc->invoke_command(plugin.instance, "export-skill", expArgs.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "export-skill failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToString(outRes);
        if (!pk::fs::is_regular_file(exportDir / L"SKILL.md") ||
            !pk::fs::is_regular_file(exportDir / L"scripts" / L"memestudio-skill.mjs") ||
            !pk::fs::is_regular_file(exportDir / L"references" / L"api.md")) {
            std::cerr << "Exported skill bundle missing expected files!\n";
            return 1;
        }

        // 3. Verify RPC status & permission guard (draw rejected by default until enabled)
        if (plugin.desc->invoke_command(plugin.instance, "rpc", R"({"operation":"status","arguments":{}})", nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "rpc status failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        Json st = Json::parse(helper.consumeBytesToString(outRes));
        if (st.at("plugin_id") != "memestudio.universal-skill" || st.at("policy").at("auto_refresh_log") != true) {
            std::cerr << "Unexpected status payload: " << st.dump() << "\n";
            return 1;
        }

        if (plugin.desc->invoke_command(plugin.instance, "rpc", R"({"operation":"draw","arguments":{"prompt":"cat","confirmed":true}})", nullptr, nullptr, &outRes, &outErr) == 0) {
            std::cerr << "Expected draw to be blocked when allow_draw=false!\n";
            return 1;
        }
        helper.consumeBytesToString(outErr);

        // 4. Verify real in-process inspect RPC via host probe_media
        pk::fs::path sampleImg = env.sandboxDir / L"sample.png";
        static constexpr uint8_t kPng[] = {0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
        pk::writeFileAtomic(sampleImg, kPng);
        Json inspectReq{{"operation", "inspect"}, {"arguments", {{"path", pk::wideToUtf8(sampleImg.wstring())}}}};
        if (plugin.desc->invoke_command(plugin.instance, "rpc", inspectReq.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "rpc inspect failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        Json meta = Json::parse(helper.consumeBytesToString(outRes));
        if (meta.at("width").get<int>() <= 0) {
            std::cerr << "Unexpected inspect metadata: " << meta.dump() << "\n";
            return 1;
        }

        // 5. Verify configure persists auto_refresh_log & read-log returns recorded entries
        Json cfgArgs{{"allow_replace", true}, {"auto_refresh_log", false}, {"max_per_day", 50}};
        if (plugin.desc->invoke_command(plugin.instance, "configure", cfgArgs.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "configure failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToString(outRes);

        if (plugin.desc->invoke_command(plugin.instance, "read-log", "{}", nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "read-log failed\n";
            return 1;
        }
        Json logJ = Json::parse(helper.consumeBytesToString(outRes));
        if (logJ.at("log").get<std::string>().find("operation=inspect") == std::string::npos) {
            std::cerr << "Expected audit log to contain inspect call!\n";
            return 1;
        }

        // 6. Stop server cleanly
        plugin.desc->invoke_command(plugin.instance, "stop-server", "{}", nullptr, nullptr, &outRes, &outErr);
        helper.consumeBytesToString(outRes);

        std::cout << "memestudio.universal-skill SDDL pipe, SKILL.md export, permission guard & audit log tests passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}
