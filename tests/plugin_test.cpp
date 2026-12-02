#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include "memestudio_plugin_test_harness.hpp"
#include <iostream>

namespace {

std::pair<int, std::string> rawLoopbackHttpPost(
    uint16_t port, std::string_view path, std::string_view authHeader, std::string_view body) {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        return {-1, ""};
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        WSACleanup();
        return {-1, ""};
    }

    std::string req = "POST " + std::string(path) + " HTTP/1.1\r\n"
                      "Host: 127.0.0.1\r\n"
                      "Content-Type: application/json\r\n";
    if (!authHeader.empty()) {
        req += "Authorization: " + std::string(authHeader) + "\r\n";
    }
    req += "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + std::string(body);
    send(s, req.data(), static_cast<int>(req.size()), 0);

    std::string resp;
    char buf[4096];
    int n = 0;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) {
        resp.append(buf, static_cast<size_t>(n));
    }
    closesocket(s);
    WSACleanup();

    int status = 0;
    auto sp1 = resp.find(' ');
    if (sp1 != std::string::npos) {
        status = std::stoi(resp.substr(sp1 + 1, 3));
    }
    auto sep = resp.find("\r\n\r\n");
    std::string respBody = (sep == std::string::npos) ? "" : resp.substr(sep + 4);
    return {status, respBody};
}

} // namespace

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
            env.lastOpenedPanelChildCount < 20) {
            std::cerr << "universal-mcp panel blank! children=" << env.lastOpenedPanelChildCount << "\n";
            return 1;
        }
        helper.consumeBytesToString(outRes);

        // 1. Verify declarative UI schema & stdio bridge asset existence
        if (plugin.desc->invoke_command(plugin.instance, MEMESTUDIO_CMD_UI_SCHEMA, "{}", nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "get-ui-schema failed\n";
            return 1;
        }
        Json schema = Json::parse(helper.consumeBytesToString(outRes));
        if (schema.at("plugin_id") != "memestudio.universal-mcp") return 1;

        if (!pk::fs::is_regular_file(pk::fs::path(argv[1]) / L"resources" / L"mcp-stdio-bridge.mjs")) {
            std::cerr << "Missing staged resources/mcp-stdio-bridge.mjs!\n";
            return 1;
        }

        // 2. Configure dedicated test port & known token, then restart HTTP MCP server
        Json cfgArgs{
            {"port", 18388},
            {"require_auth", true},
            {"auth_token", "test-mcp-secret"},
            {"auto_refresh_log", false}
        };
        if (plugin.desc->invoke_command(plugin.instance, "configure", cfgArgs.dump().c_str(), nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "configure failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToString(outRes);

        if (plugin.desc->invoke_command(plugin.instance, "start-server", "{}", nullptr, nullptr, &outRes, &outErr) != 0) {
            std::cerr << "start-server failed: " << helper.consumeBytesToString(outErr) << "\n";
            return 1;
        }
        helper.consumeBytesToString(outRes);

        // 3. Verify real loopback HTTP MCP server: 401 without token, 200 with valid Bearer token
        auto [unauthCode, _unauthBody] = rawLoopbackHttpPost(18388, "/mcp", "", R"({"jsonrpc":"2.0","id":1,"method":"initialize"})");
        if (unauthCode != 401) {
            std::cerr << "Expected HTTP 401 without Bearer token, got " << unauthCode << "\n";
            return 1;
        }

        auto [initCode, initBody] = rawLoopbackHttpPost(18388, "/mcp", "Bearer test-mcp-secret", R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
        if (initCode != 200) {
            std::cerr << "Expected HTTP 200 on MCP initialize, got " << initCode << " body=" << initBody << "\n";
            return 1;
        }
        Json initJson = Json::parse(initBody);
        if (initJson.at("result").at("serverInfo").at("name") != "memestudio-universal-mcp") {
            std::cerr << "Unexpected initialize payload: " << initBody << "\n";
            return 1;
        }

        auto [listCode, listBody] = rawLoopbackHttpPost(18388, "/mcp", "Bearer test-mcp-secret", R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
        if (listCode != 200 || Json::parse(listBody).at("result").at("tools").size() != 6) {
            std::cerr << "Unexpected tools/list response: code=" << listCode << " body=" << listBody << "\n";
            return 1;
        }

        // 4. Verify tools/call: inspect succeeds, draw blocked by default permission
        pk::fs::path sampleImg = env.sandboxDir / L"sample.png";
        static constexpr uint8_t kPng[] = {0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
        pk::writeFileAtomic(sampleImg, kPng);

        Json inspectCall{
            {"jsonrpc", "2.0"},
            {"id", 3},
            {"method", "tools/call"},
            {"params", {{"name", "memestudio_inspect"}, {"arguments", {{"path", pk::wideToUtf8(sampleImg.wstring())}}}}}
        };
        auto [inspCode, inspBody] = rawLoopbackHttpPost(18388, "/mcp", "Bearer test-mcp-secret", inspectCall.dump());
        if (inspCode != 200 || Json::parse(inspBody).at("result").at("isError") != false) {
            std::cerr << "Expected memestudio_inspect tool call to succeed: " << inspBody << "\n";
            return 1;
        }

        Json drawCall{
            {"jsonrpc", "2.0"},
            {"id", 4},
            {"method", "tools/call"},
            {"params", {{"name", "memestudio_draw"}, {"arguments", {{"prompt", "cat"}, {"confirmed", true}}}}}
        };
        auto [drawCode, drawBody] = rawLoopbackHttpPost(18388, "/mcp", "Bearer test-mcp-secret", drawCall.dump());
        if (drawCode != 200 || Json::parse(drawBody).at("result").at("isError") != true) {
            std::cerr << "Expected memestudio_draw to return MCP isError=true when unauthorized: " << drawBody << "\n";
            return 1;
        }

        // 5. Verify get-client-config & read-log & clean shutdown
        if (plugin.desc->invoke_command(plugin.instance, "get-client-config", "{}", nullptr, nullptr, &outRes, &outErr) != 0) {
            return 1;
        }
        Json clientCfg = Json::parse(helper.consumeBytesToString(outRes));
        if (clientCfg.at("endpoint") != "http://127.0.0.1:18388/mcp") return 1;

        if (plugin.desc->invoke_command(plugin.instance, "read-log", "{}", nullptr, nullptr, &outRes, &outErr) != 0) {
            return 1;
        }
        Json logJ = Json::parse(helper.consumeBytesToString(outRes));
        if (logJ.at("log").get<std::string>().find("memestudio_inspect") == std::string::npos) {
            std::cerr << "Expected MCP audit log to contain memestudio_inspect!\n";
            return 1;
        }

        plugin.desc->invoke_command(plugin.instance, "stop-server", "{}", nullptr, nullptr, &outRes, &outErr);
        helper.consumeBytesToString(outRes);

        std::cout << "memestudio.universal-mcp HTTP JSON-RPC 2.0, Bearer auth, tools/list, tools/call & stdio bridge tests passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}
