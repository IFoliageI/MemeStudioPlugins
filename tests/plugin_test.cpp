#include <cmath>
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

        // 0. Verify GUI panel populates all Z-Image paths, runtime controls & log viewer (never blank!)
        MemeStudioBytesV2 guiRes{}, guiErr{};
        if (plugin.desc->invoke_command(plugin.instance, "open-panel", "{}", nullptr, nullptr, &guiRes, &guiErr) != 0 ||
            env.lastOpenedPanelChildCount < 25) {
            std::cerr << "local z-image panel blank! children=" << env.lastOpenedPanelChildCount << "\n";
            return 1;
        }
        helper.consumeBytesToString(guiRes);

        // 0b. Verify declarative UI schema command for future WinUI 3 host
        MemeStudioBytesV2 schemaRes{}, schemaErr{};
        if (plugin.desc->invoke_command(plugin.instance, MEMESTUDIO_CMD_UI_SCHEMA, "{}", nullptr, nullptr, &schemaRes, &schemaErr) != 0) {
            std::cerr << "get-ui-schema failed: " << helper.consumeBytesToString(schemaErr) << "\n";
            return 1;
        }
        Json schema = Json::parse(helper.consumeBytesToString(schemaRes));
        if (schema.at("plugin_id") != "memestudio.z-image" || schema.at("sections").size() < 10) {
            std::cerr << "Unexpected declarative UI schema: " << schema.dump() << "\n";
            return 1;
        }

        // 1. Verify GGUF/SFT scanning + AppData isolation:
        //    - z_image_turbo-Q4_K_M.gguf -> diffusion_candidates + recommend_turbo=true
        //    - encoder_weight.gguf (general.architecture="qwen3", no "qwen" in filename) -> llm_candidates
        //    - ae.sft -> vae_candidates
        //    - partial_download.gguf -> skipped_corrupt_files
        auto modelDir = env.sandboxDir / L"models";
        pk::fs::create_directories(modelDir);

        std::vector<uint8_t> validGguf{
            'G','G','U','F', 3,0,0,0,
            0,0,0,0,0,0,0,0, // tensorCount = 0
            0,0,0,0,0,0,0,0  // kvCount = 0
        };
        pk::writeFileAtomic(modelDir / L"z_image_turbo-Q4_K_M.gguf", validGguf);

        // GGUF v3 with 1 KV entry: key="general.architecture" (len 20), type=8 (STRING), val="qwen3" (len 5)
        std::vector<uint8_t> qwen3Gguf{
            'G','G','U','F', 3,0,0,0,
            0,0,0,0,0,0,0,0, // tensorCount = 0
            1,0,0,0,0,0,0,0, // kvCount = 1
            20,0,0,0,0,0,0,0,
            'g','e','n','e','r','a','l','.','a','r','c','h','i','t','e','c','t','u','r','e',
            8,0,0,0, // GGUF_TYPE_STRING = 8
            5,0,0,0,0,0,0,0,
            'q','w','e','n','3'
        };
        pk::writeFileAtomic(modelDir / L"encoder_weight.gguf", qwen3Gguf);

        std::vector<uint8_t> dummyVae{'S','F','T',0};
        pk::writeFileAtomic(modelDir / L"ae.sft", dummyVae);

        std::vector<uint8_t> corruptGguf{'B','R','O','K','E','N'};
        pk::writeFileAtomic(modelDir / L"partial_download.gguf", corruptGguf);

        MemeStudioBytesV2 outRes{};
        MemeStudioBytesV2 outErr{};
        Json inspectArgs{{"model_directory", pk::wideToUtf8(modelDir.wstring())}};
        if (plugin.desc->invoke_command(plugin.instance, "inspect-models", inspectArgs.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "inspect-models crashed on corrupt sibling GGUF: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        Json inspectRes = Json::parse(helper.consumeBytesToString(outRes));
        if (inspectRes.at("diffusion_candidates").size() != 1 ||
            inspectRes.at("llm_candidates").size() != 1 ||
            inspectRes.at("vae_candidates").size() != 1 ||
            inspectRes.at("skipped_corrupt_files").size() != 1 ||
            inspectRes.at("recommend_turbo") != true) {
            std::cerr << "Unexpected Z-Image model scan report: " << inspectRes.dump() << "\n";
            return 1;
        }

        // 2. Verify FLUX VAE 16px alignment validation & non-destructive session endpoint override (default port 18190)
        Json cfgArgs{
            {"diffusion_model", pk::wideToUtf8((modelDir / L"z_image_turbo-Q4_K_M.gguf").wstring())},
            {"vae", pk::wideToUtf8((modelDir / L"ae.sft").wstring())},
            {"llm", pk::wideToUtf8((modelDir / L"encoder_weight.gguf").wstring())},
            {"port", 18195},
            {"strength", 0.65},
            {"session_takeover", true}
        };
        if (plugin.desc->invoke_command(plugin.instance, "configure", cfgArgs.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "configure failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToString(outRes);

        if (env.lastEndpointOverride.is_null() || env.lastEndpointOverride.at("base_url") != "http://127.0.0.1:18195/v1") {
            std::cerr << "Expected non-destructive session endpoint override on port 18195\n";
            return 1;
        }

        // 520x520 is NOT a multiple of 16 -> must be rejected cleanly
        if (plugin.desc->intercept_image_api(
                plugin.instance, "generate", R"({"size":"520x520"})", R"({"prompt":"test"})",
                nullptr, 0, nullptr, nullptr, nullptr, &outRes, &outErr) == 0) {
            std::cerr << "Expected 520x520 non-16-multiple size to fail validation!\n";
            return 1;
        }
        helper.consumeBytesToString(outErr);

        // 3. Verify native `/sdcpp/v1/img_gen` Turbo text-to-image (8 steps, CFG 1.0, NO Qwen custom_sigmas) + preview
        static constexpr uint8_t kPng[] = {0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
        int pollCalls = 0;
        env.httpHandler = [&](const Json& spec, std::string_view reqBody) -> meme::test_harness::MockHttpExchange {
            std::string url = spec.at("url").get<std::string>();
            if (url == "http://127.0.0.1:18195/sdcpp/v1/img_gen") {
                auto bj = Json::parse(reqBody);
                if (bj.at("width") != 528 || bj.at("height") != 528 ||
                    bj.at("sample_params").at("sample_steps") != 8 ||
                    bj.at("sample_params").at("guidance").at("txt_cfg") != 1.0 ||
                    bj.at("sample_params").contains("custom_sigmas") ||
                    bj.contains("init_image")) {
                    throw pk::PluginError("Unexpected Z-Image Turbo txt2img payload: " + std::string(reqBody));
                }
                return {200, false, R"({"id":"zjob_1"})", {}};
            }
            if (url == "http://127.0.0.1:18195/sdcpp/v1/jobs/zjob_1") {
                ++pollCalls;
                std::string b64 = pk::base64Encode(kPng);
                if (pollCalls == 1) {
                    return {200, false, Json{{"status", "running"}, {"preview", {{"b64_json", b64}}}}.dump(), {}};
                }
                return {200, false, Json{
                    {"status", "completed"},
                    {"result", {{"images", Json::array({{{"b64_json", b64}}})}}}
                }.dump(), {}};
            }
            throw pk::PluginError("Unexpected sd-server URL: " + url);
        };

        int previewHits = 0;
        if (plugin.desc->intercept_image_api(
                plugin.instance, "generate", R"({"size":"528x528","stream":true})", R"({"prompt":"cute sticker"})",
                nullptr, 0, nullptr,
                [](void* u, const uint8_t*, size_t, int32_t) { ++(*static_cast<int*>(u)); },
                &previewHits, &outRes, &outErr) != 0) {
            std::cerr << "Native Z-Image txt2img call failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToVec(outRes);
        if (pollCalls != 2 || previewHits != 1) {
            std::cerr << "Expected 2 job polls and 1 preview callback, got polls=" << pollCalls << " previews=" << previewHits << "\n";
            return 1;
        }

        // 4. Verify Base mode img2img (`turbo: false`, top-level `init_image` + `strength`) and `auto_refresh_log` persistence
        Json baseCfg{{"turbo", false}, {"steps", 24}, {"cfg_scale", 5.0}, {"auto_refresh_log", false}, {"session_takeover", true}};
        plugin.desc->invoke_command(plugin.instance, "configure", baseCfg.dump().c_str(), nullptr, nullptr, &outRes, &outErr);
        helper.consumeBytesToString(outRes);

        env.httpHandler = [&](const Json& spec, std::string_view reqBody) -> meme::test_harness::MockHttpExchange {
            std::string url = spec.at("url").get<std::string>();
            if (url == "http://127.0.0.1:18195/sdcpp/v1/img_gen") {
                auto bj = Json::parse(reqBody);
                if (bj.at("sample_params").at("sample_steps") != 24 ||
                    bj.at("sample_params").at("guidance").at("txt_cfg") != 5.0 ||
                    !bj.contains("init_image") ||
                    bj.at("strength").get<double>() < 0.64 || bj.at("strength").get<double>() > 0.66) {
                    throw pk::PluginError("Unexpected Z-Image Base img2img payload: " + std::string(reqBody));
                }
                return {200, false, R"({"id":"zjob_2"})", {}};
            }
            if (url == "http://127.0.0.1:18195/sdcpp/v1/jobs/zjob_2") {
                std::string b64 = pk::base64Encode(kPng);
                return {200, false, Json{
                    {"status", "completed"},
                    {"result", {{"images", Json::array({{{"b64_json", b64}}})}}}
                }.dump(), {}};
            }
            throw pk::PluginError("Unexpected sd-server URL: " + url);
        };

        MemeStudioBytesV2 initUpload{const_cast<uint8_t*>(kPng), sizeof(kPng)};
        if (plugin.desc->intercept_image_api(
                plugin.instance, "edit", R"({"size":"1024x512"})", R"({"prompt":"refine sticker"})",
                &initUpload, 1, nullptr, nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "Native Z-Image img2img call failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToVec(outRes);

        // 5. Verify cold-restart safety: reloading plugin NEVER leaves zombie session_takeover=true, while preserving auto_refresh_log
        meme::test_harness::LoadedPluginUnderTest restarted(argv[1], env);
        restarted.desc->invoke_command(restarted.instance, "status", "{}", nullptr, nullptr, &outRes, &outErr);
        Json restartSt = Json::parse(helper.consumeBytesToString(outRes));
        if (restartSt.at("session_takeover") != false || restartSt.at("auto_refresh_log") != false) {
            std::cerr << "Expected cold-restart session_takeover=false and persisted auto_refresh_log=false! got: " << restartSt.dump() << "\n";
            return 1;
        }

        // 6. Regression check: mixed GBK log file must not return empty string
        std::string mixedLog = "Vulkan device initialized\n\xB9\xFA\xBC\xCA\nModel ready\n";
        pk::writeFileAtomic(helper.dataDir() / L"sd-server.log", std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(mixedLog.data()), mixedLog.size()));
        if (plugin.desc->invoke_command(plugin.instance, "read-log", "{}", nullptr, nullptr, &outRes, &outErr) != 0) {
            return 1;
        }
        Json logJson = Json::parse(helper.consumeBytesToString(outRes));
        if (logJson.at("log").get<std::string>().find("Vulkan device initialized") == std::string::npos) {
            std::cerr << "Log reader wiped out mixed-encoding log!\n";
            return 1;
        }

        // 7. Confirm plugin stageDir stayed 100% read-only clean

        // LoRA mounting verification: multi-LoRA `path:weight` parsing, relative path resolution, structured `lora` payload & persistence
        {
            auto loraDir = env.sandboxDir / L"loras";
            pk::fs::create_directories(loraDir / L"styles");
            pk::writeFileAtomic(loraDir / L"styles" / L"anime_style_lora.safetensors", std::vector<uint8_t>{'L','O','R','A'});
            pk::writeFileAtomic(loraDir / L"detail_adapter.safetensors", std::vector<uint8_t>{'L','O','R','A'});

            // inspect-models must classify LoRA safetensors into lora_candidates (not diffusion_candidates)
            Json loraScanArgs{{"model_directory", pk::wideToUtf8(loraDir.wstring())}};
            if (plugin.desc->invoke_command(plugin.instance, "inspect-models", loraScanArgs.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
                std::cerr << "LoRA inspect-models failed: " << helper.consumeBytesToString(outErr) << "\n";
                return 1;
            }
            Json loraScan = Json::parse(helper.consumeBytesToString(outRes));
            if (loraScan.at("lora_candidates").size() != 1) {
                std::cerr << "Expected 1 lora_candidate, got: " << loraScan.dump() << "\n";
                return 1;
            }

            std::string spec = pk::wideToUtf8((loraDir / L"styles" / L"anime_style_lora.safetensors").wstring()) + ":0.75; " +
                               pk::wideToUtf8((loraDir / L"detail_adapter.safetensors").wstring()) + ":1.0";
            Json loraCfg{
                {"lora_dir", ""},
                {"lora_spec", spec},
                {"port", 18240},
                {"session_takeover", true}
            };
            if (plugin.desc->invoke_command(plugin.instance, "configure", loraCfg.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
                std::cerr << "LoRA configure failed: " << helper.consumeBytesToString(outErr) << "\n";
                return 1;
            }
            Json loraCfgOut = Json::parse(helper.consumeBytesToString(outRes));
            if (loraCfgOut.at("loras").size() != 2) {
                std::cerr << "Expected 2 parsed loras, got: " << loraCfgOut.dump() << "\n";
                return 1;
            }

            bool sawStructuredLora = false;
            static constexpr uint8_t kLoraPng[] = {0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
            env.httpHandler = [&](const Json& hSpec, std::string_view reqBody) -> meme::test_harness::MockHttpExchange {
                std::string url = hSpec.at("url").get<std::string>();
                if (url == "http://127.0.0.1:18240/sdcpp/v1/img_gen") {
                    auto bj = Json::parse(reqBody);
                    if (!bj.contains("lora") || !bj["lora"].is_array() || bj["lora"].size() != 2) {
                        throw pk::PluginError("Expected structured lora array of size 2: " + std::string(reqBody));
                    }
                    std::string p0 = bj["lora"][0].at("path").get<std::string>();
                    double m0 = bj["lora"][0].at("multiplier").get<double>();
                    std::string p1 = bj["lora"][1].at("path").get<std::string>();
                    if (p0 != "styles/anime_style_lora.safetensors" || std::abs(m0 - 0.75) > 1e-3 ||
                        p1 != "detail_adapter.safetensors") {
                        throw pk::PluginError("Unexpected relative lora entries: " + bj["lora"].dump());
                    }
                    sawStructuredLora = true;
                    return {200, false, R"({"id":"lora_job_1"})", {}};
                }
                if (url == "http://127.0.0.1:18240/sdcpp/v1/jobs/lora_job_1") {
                    std::string b64 = pk::base64Encode(kLoraPng);
                    Json imgItem = Json::object();
                    imgItem["b64_json"] = b64;
                    Json resObj = Json::object();
                    resObj["images"] = Json::array({imgItem});
                    Json jobObj = Json::object();
                    jobObj["status"] = "completed";
                    jobObj["result"] = resObj;
                    return {200, false, jobObj.dump(), {}};
                }
                throw pk::PluginError("Unexpected LoRA test URL: " + url);
            };

            if (plugin.desc->intercept_image_api(
                    plugin.instance, "generate", R"({"size":"512x512"})", R"({"prompt":"lora style test"})",
                    nullptr, 0, nullptr, nullptr, nullptr, &outRes, &outErr) != 0 || !sawStructuredLora) {
                std::cerr << "LoRA generate failed: " << helper.consumeBytesToString(outErr) << "\n";
                return 1;
            }
            helper.consumeBytesToVec(outRes);

            // Verify LoRA list persists across cold restart
            meme::test_harness::LoadedPluginUnderTest restartedLora(argv[1], env);
            restartedLora.desc->invoke_command(restartedLora.instance, "status", "{}", nullptr, nullptr, &outRes, &outErr);
            Json stLora = Json::parse(helper.consumeBytesToString(outRes));
            if (stLora.at("loras").size() != 2) {
                std::cerr << "LoRA config did not persist across restart: " << stLora.dump() << "\n";
                return 1;
            }
        }

        if (pk::fs::exists(pk::fs::path(argv[1]) / L"z-image-config.json") ||
            pk::fs::exists(pk::fs::path(argv[1]) / L".env")) {
            std::cerr << "Plugin polluted its installation directory!\n";
            return 1;
        }

        std::cout << "memestudio.z-image native runner, GGUF qwen3/FLUX VAE scan, txt2img/img2img & AppData isolation tests passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}
