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

        // 0. Verify GUI panel populates all MiniMax-H3-Image controls & log viewer
        MemeStudioBytesV2 guiRes{}, guiErr{};
        if (plugin.desc->invoke_command(plugin.instance, "open-panel", "{}", nullptr, nullptr, &guiRes, &guiErr) != 0 ||
            env.lastOpenedPanelChildCount < 30) {
            std::cerr << "local minimax-h3-image panel blank! children=" << env.lastOpenedPanelChildCount << "\n";
            return 1;
        }
        helper.consumeBytesToString(guiRes);

        // 0b. Verify declarative UI schema
        MemeStudioBytesV2 schemaRes{}, schemaErr{};
        if (plugin.desc->invoke_command(plugin.instance, MEMESTUDIO_CMD_UI_SCHEMA, "{}", nullptr, nullptr, &schemaRes, &schemaErr) != 0) {
            std::cerr << "get-ui-schema failed: " << helper.consumeBytesToString(schemaErr) << "\n";
            return 1;
        }
        Json schema = Json::parse(helper.consumeBytesToString(schemaRes));
        if (schema.at("plugin_id") != "memestudio.minimax-h3-image" || schema.at("sections").size() < 14) {
            std::cerr << "Unexpected declarative UI schema: " << schema.dump() << "\n";
            return 1;
        }

        // 1. Verify 5-slot model scanning (diffusion, vae, llm, connector/ClipProj, mmproj + corrupt skip)
        auto modelDir = env.sandboxDir / L"models";
        pk::fs::create_directories(modelDir);

        std::vector<uint8_t> validGguf{
            'G','G','U','F', 3,0,0,0,
            0,0,0,0,0,0,0,0,
            0,0,0,0,0,0,0,0
        };
        pk::writeFileAtomic(modelDir / L"MiniMax-H3-Image-UD-Q4_K_XL.gguf", validGguf);
        pk::writeFileAtomic(modelDir / L"p-h3-image_text_encoder_int8_convrot.safetensors", std::vector<uint8_t>{'S','F','T',0});
        pk::writeFileAtomic(modelDir / L"minimax_h3_image_vae_fp16.safetensors", std::vector<uint8_t>{'S','F','T',0});
        pk::writeFileAtomic(modelDir / L"mmh3-4b-ClipProj-v3.1.safetensors", std::vector<uint8_t>{'S','F','T',0});
        pk::writeFileAtomic(modelDir / L"mmproj-Qwen3-VL-4B.gguf", validGguf);
        pk::writeFileAtomic(modelDir / L"corrupt_part.gguf", std::vector<uint8_t>{'B','A','D'});

        MemeStudioBytesV2 outRes{}, outErr{};
        Json inspectArgs{{"model_directory", pk::wideToUtf8(modelDir.wstring())}};
        if (plugin.desc->invoke_command(plugin.instance, "inspect-models", inspectArgs.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "inspect-models failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        Json inspectRes = Json::parse(helper.consumeBytesToString(outRes));
        if (inspectRes.at("diffusion_candidates").size() != 1 ||
            inspectRes.at("vae_candidates").size() != 1 ||
            inspectRes.at("llm_candidates").size() != 1 ||
            inspectRes.at("connector_candidates").size() != 1 ||
            inspectRes.at("mmproj_candidates").size() != 1 ||
            inspectRes.at("skipped_corrupt_files").size() != 1) {
            std::cerr << "Unexpected MiniMax-H3-Image scan report: " << inspectRes.dump() << "\n";
            return 1;
        }

        // 2. Verify 32px alignment validation & endpoint override
        Json cfgArgs{
            {"diffusion_model", pk::wideToUtf8((modelDir / L"MiniMax-H3-Image-UD-Q4_K_XL.gguf").wstring())},
            {"vae", pk::wideToUtf8((modelDir / L"minimax_h3_image_vae_fp16.safetensors").wstring())},
            {"llm", pk::wideToUtf8((modelDir / L"p-h3-image_text_encoder_int8_convrot.safetensors").wstring())},
            {"port", 18197},
            {"session_takeover", true}
        };
        if (plugin.desc->invoke_command(plugin.instance, "configure", cfgArgs.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "configure failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToString(outRes);

        // 528x528 is divisible by 16 but NOT 32 -> must be rejected!
        if (plugin.desc->intercept_image_api(
                plugin.instance, "generate", R"({"size":"528x528"})", R"({"prompt":"test"})",
                nullptr, 0, nullptr, nullptr, nullptr, &outRes, &outErr) == 0) {
            std::cerr << "Expected non-32-multiple size 528x528 to fail!\n";
            return 1;
        }
        helper.consumeBytesToString(outErr);

        // 3. Verify 6-step PDD custom_sigmas, default 2048x2048 for "auto", vae_tiling_params, and multi-reference ref_images
        static constexpr uint8_t kPng[] = {0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
        env.httpHandler = [&](const Json& spec, std::string_view reqBody) -> meme::test_harness::MockHttpExchange {
            std::string url = spec.at("url").get<std::string>();
            if (url == "http://127.0.0.1:18197/sdcpp/v1/img_gen") {
                auto bj = Json::parse(reqBody);
                if (bj.at("width") != 2048 || bj.at("height") != 2048 ||
                    bj.at("sample_params").at("sample_steps") != 6 ||
                    bj.at("sample_params").at("guidance").at("txt_cfg") != 1.0 ||
                    bj.at("sample_params").at("custom_sigmas").size() != 7 ||
                    bj.at("vae_tiling_params").at("enabled") != true ||
                    bj.at("ref_images").size() != 2) {
                    throw pk::PluginError("Unexpected MiniMax-H3-Image payload: " + std::string(reqBody));
                }
                return {200, false, R"({"id":"mmjob_1"})", {}};
            }
            if (url == "http://127.0.0.1:18197/sdcpp/v1/jobs/mmjob_1") {
                std::string b64 = pk::base64Encode(kPng);
                return {200, false, Json{{"status", "completed"}, {"result", {{"images", Json::array({{{"b64_json", b64}}})}}}}.dump(), {}};
            }
            throw pk::PluginError("Unexpected URL: " + url);
        };

        MemeStudioBytesV2 refs[2]{
            {const_cast<uint8_t*>(kPng), sizeof(kPng)},
            {const_cast<uint8_t*>(kPng), sizeof(kPng)}
        };
        if (plugin.desc->intercept_image_api(
                plugin.instance, "edit", R"({"size":"auto"})", R"({"prompt":"Edit <Picture 1> using style of <Picture 2>."})",
                refs, 2, nullptr, nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "MiniMax-H3-Image multi-ref edit failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToVec(outRes);

        // 4. Cold-restart safety & AppData isolation
        meme::test_harness::LoadedPluginUnderTest restarted(argv[1], env);
        restarted.desc->invoke_command(restarted.instance, "status", "{}", nullptr, nullptr, &outRes, &outErr);
        Json restartSt = Json::parse(helper.consumeBytesToString(outRes));
        if (restartSt.at("session_takeover") != false || restartSt.at("vae_tiling") != true) {
            std::cerr << "Unexpected cold-restart state: " << restartSt.dump() << "\n";
            return 1;
        }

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
                {"port", 18242},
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
                if (url == "http://127.0.0.1:18242/sdcpp/v1/img_gen") {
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
                if (url == "http://127.0.0.1:18242/sdcpp/v1/jobs/lora_job_1") {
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

        if (pk::fs::exists(pk::fs::path(argv[1]) / L"minimax-h3-image-config.json")) {
            std::cerr << "Plugin polluted its installation directory!\n";
            return 1;
        }

        std::cout << "memestudio.minimax-h3-image tests passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}
