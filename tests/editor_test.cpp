// The map editor's shell (docs/editor.md, stage 1): a window point in the
// game panel's coordinates, the steady size of the game's target, and the
// MCP server: its JSON-RPC answers (both protocol eras), the token, the
// Origin check, the read-only mode, and a real HTTP round trip.

#include <openrts/core/json5.hpp>
#include <openrts/editor/host.hpp>
#include <openrts/mcp/endpoint.hpp>
#include <openrts/mcp/http_server.hpp>

#include <cmath>
#include <iostream>
#include <string>

namespace {

namespace json5 = openrts::core::json5;
namespace mcp = openrts::mcp;
namespace editor = openrts::editor;

int failures = 0;

void check(const bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

[[nodiscard]] bool near(const float a, const float b) {
    return std::abs(a - b) < 1e-5f;
}

constexpr std::uint16_t test_port = 47615;
constexpr const char* token = "secret-token";

[[nodiscard]] mcp::Endpoint make_endpoint() {
    mcp::Endpoint endpoint({.name = "openrts-editor", .title = "test", .version = "0.0.0", .instructions = "test instructions"}, token,
                           test_port);
    endpoint.add_tool({.name = "echo",
                       .title = "Echo",
                       .description = "Gives back its text.",
                       .input_schema = mcp::object_schema({{"text", mcp::typed_schema("string", "what to give back")}}, {"text"}),
                       .changes = false,
                       .call = [](const json5::Value& arguments, const mcp::Reply& reply) {
                           const auto* text = arguments.find("text");
                           reply(mcp::text_result(text && text->is_string() ? text->string : "(none)"));
                       }});
    endpoint.add_tool({.name = "play_control",
                       .title = "Play",
                       .description = "Changes the game.",
                       .input_schema = mcp::object_schema({}),
                       .changes = true,
                       .call = [](const json5::Value&, const mcp::Reply& reply) { reply(mcp::text_result("played")); }});
    endpoint.add_resource({.uri = "openrts://editor/state", .name = "state", .description = "the state", .read = [] { return "{\"tab\":\"edit\"}"; }});
    return endpoint;
}

[[nodiscard]] mcp::HttpRequest post(std::string body, const bool with_token = true) {
    mcp::HttpRequest request{.method = "POST", .target = "/mcp", .body = std::move(body)};
    request.headers.emplace_back("Content-Type", "application/json");
    if (with_token) request.headers.emplace_back("Authorization", std::string("Bearer ") + token);
    return request;
}

// The answer's JSON, or null when it is not JSON.
[[nodiscard]] json5::Value parsed(const mcp::HttpResponse& response) {
    auto result = json5::parse(response.body);
    return result.ok() ? *result.value : json5::Value{};
}

[[nodiscard]] const json5::Value* at(const json5::Value& value, std::initializer_list<std::string_view> keys) {
    const json5::Value* v = &value;
    for (const auto key : keys) {
        if (!v || !v->is_object()) return nullptr;
        v = v->find(key);
    }
    return v;
}

void ndc_tests() {
    const auto centre = editor::to_ndc(100.0f, 50.0f, 200.0f, 100.0f, 200.0, 100.0);
    check(centre && near(centre->x, 0.0f) && near(centre->y, 0.0f), "the panel's centre is NDC 0, 0");
    const auto corner = editor::to_ndc(100.0f, 50.0f, 200.0f, 100.0f, 100.0, 50.0);
    check(corner && near(corner->x, -1.0f) && near(corner->y, 1.0f), "the top left corner is NDC -1, 1 (y up)");
    const auto right = editor::to_ndc(100.0f, 50.0f, 200.0f, 100.0f, 250.0, 125.0);
    check(right && near(right->x, 0.5f) && near(right->y, -0.5f), "a point three quarters across and down");
    check(!editor::to_ndc(100.0f, 50.0f, 200.0f, 100.0f, 99.0, 60.0), "left of the panel: nothing");
    check(!editor::to_ndc(100.0f, 50.0f, 200.0f, 100.0f, 300.0, 60.0), "its right edge: outside");
    check(!editor::to_ndc(100.0f, 50.0f, 0.0f, 100.0f, 100.0, 60.0), "a panel with no width: nothing");
}

void steady_size_tests() {
    editor::SteadySize steady;
    auto size = steady.update(800, 600, false);
    check(size.first == 800 && size.second == 600, "the first size is taken at once");
    size = steady.update(820, 600, false);
    check(size.first == 800, "a new size waits (the old picture stretched)");
    size = steady.update(820, 600, false);
    check(size.first == 800, "one frame the same: still waits");
    size = steady.update(820, 600, false);
    check(size.first == 820, "two frames the same: taken");
    size = steady.update(900, 700, true);
    check(size.first == 900 && size.second == 700, "the mouse let go: taken at once");
}

void endpoint_tests() {
    auto endpoint = make_endpoint();

    // The older era: initialize, then requests with no _meta.
    auto response = endpoint.handle(post(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18",
        "capabilities":{},"clientInfo":{"name":"test-client","version":"1.0"}}})"));
    auto body = parsed(response);
    check(response.status == 200, "initialize: 200");
    const auto* version = at(body, {"result", "protocolVersion"});
    check(version && version->string == "2025-06-18", "initialize: the client's version kept");
    const auto* name = at(body, {"result", "serverInfo", "name"});
    check(name && name->string == "openrts-editor", "initialize: the server's name");
    check(at(body, {"result", "capabilities", "tools"}) != nullptr, "initialize: tools offered");
    check(endpoint.client() == "test-client 1.0", "the client's name remembered");

    response = endpoint.handle(post(R"({"jsonrpc":"2.0","method":"notifications/initialized"})"));
    check(response.status == 202, "a notification: 202, nothing to answer");

    response = endpoint.handle(post(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})"));
    body = parsed(response);
    const auto* tools = at(body, {"result", "tools"});
    check(tools && tools->is_array() && tools->items.size() == 2, "tools/list: both tools");
    if (tools && tools->items.size() == 2) {
        const auto* read_only = at(tools->items[0], {"annotations", "readOnlyHint"});
        check(read_only && read_only->boolean, "the echo tool is read-only");
        check(at(tools->items[0], {"inputSchema", "properties", "text"}) != nullptr, "its schema lists text");
    }

    response = endpoint.handle(post(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hello"}}})"));
    body = parsed(response);
    const auto* content = at(body, {"result", "content"});
    check(content && content->is_array() && !content->items.empty() && at(content->items[0], {"text"})
              && at(content->items[0], {"text"})->string == "hello",
          "tools/call: the tool's answer");
    const auto* is_error = at(body, {"result", "isError"});
    check(is_error && !is_error->boolean, "tools/call: not an error");

    response = endpoint.handle(post(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"nothing"}})"));
    body = parsed(response);
    check(at(body, {"error", "code"}) && at(body, {"error", "code"})->number == -32602, "an unknown tool: invalid params");

    response = endpoint.handle(post(R"({"jsonrpc":"2.0","id":5,"method":"resources/read","params":{"uri":"openrts://editor/state"}})"));
    body = parsed(response);
    const auto* contents = at(body, {"result", "contents"});
    check(contents && contents->is_array() && !contents->items.empty() && at(contents->items[0], {"text"})
              && at(contents->items[0], {"text"})->string == "{\"tab\":\"edit\"}",
          "resources/read: the resource's text");

    response = endpoint.handle(post(R"({"jsonrpc":"2.0","id":6,"method":"no/such"})"));
    body = parsed(response);
    check(at(body, {"error", "code"}) && at(body, {"error", "code"})->number == -32601, "an unknown method: method not found");

    // No token, a wrong one, a browser's page.
    response = endpoint.handle(post(R"({"jsonrpc":"2.0","id":7,"method":"ping"})", false));
    check(response.status == 401, "no token: 401");
    bool www = false;
    for (const auto& [key, value] : response.headers) www = www || key == "WWW-Authenticate";
    check(www, "401 names Bearer (WWW-Authenticate)");
    auto wrong = post(R"({"jsonrpc":"2.0","id":8,"method":"ping"})", false);
    wrong.headers.emplace_back("Authorization", "Bearer guessed");
    check(endpoint.handle(wrong).status == 401, "a wrong token: 401");
    auto foreign = post(R"({"jsonrpc":"2.0","id":9,"method":"ping"})");
    foreign.headers.emplace_back("Origin", "https://evil.example");
    check(endpoint.handle(foreign).status == 403, "a foreign Origin: 403");
    auto local = post(R"({"jsonrpc":"2.0","id":10,"method":"ping"})");
    local.headers.emplace_back("Origin", "http://127.0.0.1:" + std::to_string(test_port));
    check(endpoint.handle(local).status == 200, "the editor's own Origin: allowed");
    auto get = post("");
    get.method = "GET";
    check(endpoint.handle(get).status == 405, "GET: no stream (405)");
    auto elsewhere = post(R"({"jsonrpc":"2.0","id":11,"method":"ping"})");
    elsewhere.target = "/other";
    check(endpoint.handle(elsewhere).status == 404, "another path: 404");
    check(endpoint.handle(post("{not json")).status == 400, "not JSON: 400");

    // The newer era: the version in _meta and in the headers, no initialize.
    auto modern = post(R"({"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"echo","arguments":{"text":"new"},
        "_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientInfo":{"name":"modern","version":"2"}}}})");
    modern.headers.emplace_back("MCP-Protocol-Version", "2026-07-28");
    modern.headers.emplace_back("Mcp-Method", "tools/call");
    modern.headers.emplace_back("Mcp-Name", "echo");
    response = endpoint.handle(modern);
    body = parsed(response);
    check(response.status == 200 && at(body, {"result", "content"}) != nullptr, "the newer era: a tool called");
    check(endpoint.client() == "modern 2", "the newer era: the client from _meta");
    auto mismatch = post(R"({"jsonrpc":"2.0","id":13,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})");
    mismatch.headers.emplace_back("MCP-Protocol-Version", "2026-07-28");
    mismatch.headers.emplace_back("Mcp-Method", "tools/call");
    check(endpoint.handle(mismatch).status == 400, "the newer era: Mcp-Method not the method's: 400");
    auto discover = post(R"({"jsonrpc":"2.0","id":14,"method":"server/discover"})");
    body = parsed(endpoint.handle(discover));
    const auto* versions = at(body, {"result", "supportedVersions"});
    check(versions && versions->is_array() && versions->items.size() == mcp::supported_versions().size(), "server/discover: the versions");

    // Read only: the changing tools hidden and refused.
    endpoint.set_read_only(true);
    body = parsed(endpoint.handle(post(R"({"jsonrpc":"2.0","id":15,"method":"tools/list"})")));
    tools = at(body, {"result", "tools"});
    check(tools && tools->items.size() == 1, "read only: only the read-only tool listed");
    body = parsed(endpoint.handle(post(R"({"jsonrpc":"2.0","id":16,"method":"tools/call","params":{"name":"play_control"}})")));
    is_error = at(body, {"result", "isError"});
    check(is_error && is_error->boolean, "read only: a changing tool refused");
    check(endpoint.requests() == 14, "the requests counted (the refused ones before the count not)");
}

void http_tests() {
    auto endpoint = make_endpoint();
    mcp::HttpServer server;
    std::string error;
    if (!server.start(0, [&endpoint](const mcp::HttpRequest& request) { return endpoint.handle(request); }, error)) {
        check(false, "the HTTP server starts on a free port: " + error);
        return;
    }
    endpoint.set_port(server.port());
    check(server.running() && server.port() != 0, "the HTTP server listens");
    mcp::HttpResponse response;
    const bool exchanged = mcp::http_exchange(
        server.port(), post(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"echo","arguments":{"text":"über HTTP"}}})"),
        response, error);
    check(exchanged, "an HTTP round trip: " + error);
    const auto body = parsed(response);
    const auto* content = at(body, {"result", "content"});
    check(response.status == 200 && content && !content->items.empty() && at(content->items[0], {"text"})
              && at(content->items[0], {"text"})->string == "über HTTP",
          "over HTTP: the tool's answer (UTF-8 kept)");
    mcp::HttpResponse refused;
    check(mcp::http_exchange(server.port(), post(R"({"jsonrpc":"2.0","id":2,"method":"ping"})", false), refused, error) && refused.status == 401,
          "over HTTP: no token, 401");
    server.stop();
    check(!server.running(), "the HTTP server stops");
}

} // namespace

int main() {
    ndc_tests();
    steady_size_tests();
    endpoint_tests();
    http_tests();
    if (failures == 0) std::cout << "editor: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
