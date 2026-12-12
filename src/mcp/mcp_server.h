#pragma once
// The MCP server: Model Context Protocol over Streamable HTTP (one JSON response per POST, no SSE),
// so a language model client (Claude Code, Claude Desktop through a bridge, any MCP client) can
// call Chameleon's tools. One server per process, shared by every Chameleon instance.
//
// Security: it listens on 127.0.0.1 only, every request carries "Authorization: Bearer <token>",
// and the Host and Origin headers must name this computer (no DNS rebinding from a web page).
//
// Threads: HTTP requests run on the server's own threads. A tool call is queued and waits there;
// the main thread takes the calls (TakeCalls, from an instance's idle timer) and answers each once,
// now or later (a render answers when it finishes). A call nobody takes within kTakeTimeoutMs, or
// that is not answered within kCallTimeoutMs, gets an error.

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace httplib
{
class Server;
}

namespace scc::mcp
{

/// The text of a tool result, the "content" items of an MCP CallToolResult.
nlohmann::json TextContent(const std::string& text);
nlohmann::json ImageContent(const std::vector<uint8_t>& png);
/// Base64 (RFC 4648) of bytes, for blobs.
std::string Base64Of(const std::vector<uint8_t>& bytes);
/// A CallToolResult with isError set and one text item.
nlohmann::json ToolError(const std::string& message);

/// One tools/call. reply: the CallToolResult ({"content": [...], "isError": bool}); call it once,
/// on any thread. Calling it after the client gave up is harmless.
struct ToolCall
{
    std::string name;
    nlohmann::json args;
    std::function<void(nlohmann::json result)> reply;
};

class Server
{
public:
    static Server& Instance();

    static constexpr int kTakeTimeoutMs = 10000;
    static constexpr int kCallTimeoutMs = 120000;

    /// The tools (the tools/list "tools" array) and the instructions initialize returns. Set once
    /// before the first Configure.
    void SetTools(nlohmann::json tools, std::string instructions);

    /// MCP resources (resources/list, resources/read): called on the server's threads, so it
    /// must be safe there. method is "resources/list" or "resources/read"; it returns the
    /// result, or throws std::runtime_error. Set once before the first Configure.
    using ResourceProvider = std::function<nlohmann::json(const std::string& method, const nlohmann::json& params)>;
    void SetResources(ResourceProvider provider);

    /// Starts, restarts or stops the server to match. Main thread.
    void Configure(bool enabled, int port, const std::string& token);
    void Stop();

    /// The calls waiting for the main thread.
    std::vector<ToolCall> TakeCalls();

    struct Status
    {
        bool running = false;
        int port = 0;
        std::string error; ///< why it is not running (the port is taken)
        uint64_t calls = 0; ///< tools/call requests served
        std::string lastClient; ///< clientInfo name and version of the last initialize
    };
    Status GetStatus();

    ~Server();

private:
    Server() = default;
    struct Pending;
    void Handle(const std::string& body, const std::string& host, const std::string& origin, const std::string& auth, int& status,
                std::string& response);
    nlohmann::json CallTool(const nlohmann::json& params);

    std::mutex m_mutex; ///< everything below
    nlohmann::json m_tools = nlohmann::json::array();
    ResourceProvider m_resources;
    std::string m_instructions;
    std::unique_ptr<httplib::Server> m_http;
    std::thread m_thread;
    bool m_enabled = false;
    int m_port = 0;
    std::string m_token;
    Status m_status;
    std::deque<std::shared_ptr<Pending>> m_queue;
    std::vector<std::weak_ptr<Pending>> m_inflight; ///< every call not answered yet, for Stop
};

/// 32 random bytes as 64 hex digits.
std::string NewToken();

} // namespace scc::mcp
