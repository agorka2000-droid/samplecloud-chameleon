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
#include <chrono>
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

    /// What the clients did lately (kRecentSeconds): the editor's badge colors by it.
    enum class Activity
    {
        Idle,     ///< no request lately
        Accepted, ///< a client was served
        Rejected, ///< the latest request was refused (a wrong token, another origin)
    };
    static constexpr int kRecentSeconds = 30;

    struct Client
    {
        std::string name, version; ///< clientInfo of its initialize, when it sent one
        std::string userAgent;
        std::string address;
        int port = 0;
        std::chrono::steady_clock::time_point seen;
    };

    struct Status
    {
        bool running = false;
        int port = 0;
        std::string error; ///< why it is not running (the port is taken)
        uint64_t calls = 0; ///< tools/call requests served
        std::string lastClient; ///< clientInfo name and version of the last initialize
        Activity activity = Activity::Idle;
        std::vector<Client> clients;  ///< served lately, the newest first
        std::string rejectionReason;  ///< why the latest refused request was refused
        bool invalidToken = false;    ///< a request with a wrong token lately: a client has an old one
    };
    /// The status, with activity and clients worked out for now.
    Status GetStatus();

    ~Server();

private:
    Server() = default;
    struct Pending;
    struct Request
    {
        std::string body, host, origin, auth, userAgent, address;
        int port = 0;
    };
    void Handle(const Request& req, int& status, std::string& response);
    void Seen(const Request& req, const nlohmann::json* clientInfo);
    void Refused(const std::string& reason, bool badToken);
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
    std::vector<Client> m_clients; ///< the clients seen, the newest first (at most 8)
    std::chrono::steady_clock::time_point m_lastAccepted, m_lastRejected, m_lastBadToken;
    std::deque<std::shared_ptr<Pending>> m_queue;
    std::vector<std::weak_ptr<Pending>> m_inflight; ///< every call not answered yet, for Stop
};

/// 32 random bytes as 64 hex digits.
std::string NewToken();

} // namespace scc::mcp
