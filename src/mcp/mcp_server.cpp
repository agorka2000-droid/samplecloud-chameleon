#include "mcp_server.h"

#include "plugin_info.h"

#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <random>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#endif

namespace scc::mcp
{

namespace
{

constexpr const char* kProtocolVersions[] = {"2025-11-25", "2025-06-18", "2025-03-26"};
constexpr size_t kMaxBody = 4u * 1024 * 1024;

std::string Base64(const std::vector<uint8_t>& in)
{
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3)
    {
        const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8) | in[i + 2];
        out += t[v >> 18], out += t[(v >> 12) & 63], out += t[(v >> 6) & 63], out += t[v & 63];
    }
    if (i + 1 == in.size())
    {
        const uint32_t v = uint32_t(in[i]) << 16;
        out += t[v >> 18], out += t[(v >> 12) & 63], out += "==";
    }
    else if (i + 2 == in.size())
    {
        const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8);
        out += t[v >> 18], out += t[(v >> 12) & 63], out += t[(v >> 6) & 63], out += '=';
    }
    return out;
}

bool SameSecret(const std::string& a, const std::string& b)
{
    // constant time for equal lengths
    if (a.size() != b.size()) return false;
    unsigned char d = 0;
    for (size_t i = 0; i < a.size(); ++i) d |= static_cast<unsigned char>(a[i] ^ b[i]);
    return d == 0;
}

std::string Lower(std::string s)
{
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/// "127.0.0.1:8767", "localhost", "[::1]:8767": a name of this computer, and the port if given.
bool LocalAuthority(const std::string& authority, int port)
{
    std::string host = Lower(authority), p;
    if (!host.empty() && host[0] == '[')
    {
        const size_t close = host.find(']');
        if (close == std::string::npos) return false;
        p = close + 1 < host.size() && host[close + 1] == ':' ? host.substr(close + 2) : "";
        host = host.substr(0, close + 1);
    }
    else if (const size_t colon = host.rfind(':'); colon != std::string::npos)
    {
        p = host.substr(colon + 1);
        host = host.substr(0, colon);
    }
    if (host != "127.0.0.1" && host != "localhost" && host != "[::1]") return false;
    return p.empty() || p == std::to_string(port);
}

nlohmann::json RpcError(const nlohmann::json& id, int code, const std::string& message)
{
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

} // namespace

nlohmann::json TextContent(const std::string& text) { return {{"type", "text"}, {"text", text}}; }

std::string Base64Of(const std::vector<uint8_t>& bytes) { return Base64(bytes); }

nlohmann::json ImageContent(const std::vector<uint8_t>& png) { return {{"type", "image"}, {"data", Base64(png)}, {"mimeType", "image/png"}}; }

nlohmann::json ToolError(const std::string& message) { return {{"content", nlohmann::json::array({TextContent(message)})}, {"isError", true}}; }

std::string NewToken()
{
    uint8_t bytes[32] = {};
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
#endif
    {
        std::random_device rd;
        for (auto& b : bytes) b = uint8_t(rd());
    }
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (uint8_t b : bytes) out += hex[b >> 4], out += hex[b & 15];
    return out;
}

// ---------------------------------------------------------------------------- calls

struct Server::Pending
{
    std::mutex mutex;
    std::condition_variable cv;
    bool taken = false, done = false;
    nlohmann::json result;
    std::string name;
    nlohmann::json args;

    void Finish(nlohmann::json r)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (done) return;
            result = std::move(r);
            done = true;
        }
        cv.notify_all();
    }
};

Server& Server::Instance()
{
    static Server s;
    return s;
}

Server::~Server() { Stop(); }

void Server::SetResources(ResourceProvider provider)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_resources = std::move(provider);
}

void Server::SetTools(nlohmann::json tools, std::string instructions)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_tools = std::move(tools);
    m_instructions = std::move(instructions);
}

std::vector<ToolCall> Server::TakeCalls()
{
    std::deque<std::shared_ptr<Pending>> queue;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        queue.swap(m_queue);
    }
    std::vector<ToolCall> out;
    for (auto& p : queue)
    {
        {
            std::lock_guard<std::mutex> lock(p->mutex);
            p->taken = true;
        }
        p->cv.notify_all();
        out.push_back({p->name, p->args, [p](nlohmann::json r) { p->Finish(std::move(r)); }});
    }
    return out;
}

nlohmann::json Server::CallTool(const nlohmann::json& params)
{
    auto p = std::make_shared<Pending>();
    p->name = params.value("name", "");
    p->args = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_enabled) return ToolError("The MCP server is stopping");
        m_queue.push_back(p);
        m_inflight.erase(std::remove_if(m_inflight.begin(), m_inflight.end(), [](const std::weak_ptr<Pending>& w) { return w.expired(); }),
                         m_inflight.end());
        m_inflight.push_back(p);
        ++m_status.calls;
    }
    std::unique_lock<std::mutex> lock(p->mutex);
    if (!p->cv.wait_for(lock, std::chrono::milliseconds(kTakeTimeoutMs), [&] { return p->taken || p->done; }))
    {
        lock.unlock();
        {
            std::lock_guard<std::mutex> q(m_mutex);
            m_queue.erase(std::remove(m_queue.begin(), m_queue.end(), p), m_queue.end());
        }
        return ToolError("Chameleon did not take the call: its instances are busy, or none is open in the DAW");
    }
    if (!p->cv.wait_for(lock, std::chrono::milliseconds(kCallTimeoutMs), [&] { return p->done; }))
        return ToolError("The call timed out in Chameleon");
    return p->result;
}

void Server::Handle(const std::string& body, const std::string& host, const std::string& origin, const std::string& auth, int& status,
                    std::string& response)
{
    int port = 0;
    std::string token, instructions;
    nlohmann::json tools;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        port = m_port;
        token = m_token;
    }
    if (!LocalAuthority(host, port) || (!origin.empty() && !(Lower(origin).rfind("http://", 0) == 0 && LocalAuthority(origin.substr(7), port))))
    {
        status = 403;
        response = R"({"error":"Chameleon's MCP server takes requests from this computer only"})";
        return;
    }
    const std::string bearer = "Bearer ";
    if (token.empty() || auth.size() <= bearer.size() || Lower(auth.substr(0, bearer.size())) != "bearer " ||
        !SameSecret(auth.substr(bearer.size()), token))
    {
        status = 401;
        response = R"({"error":"missing or wrong bearer token: copy it from Chameleon's Settings page"})";
        return;
    }

    nlohmann::json req = nlohmann::json::parse(body, nullptr, false);
    status = 200;
    if (req.is_discarded() || !req.is_object())
    {
        response = RpcError(nullptr, -32700, req.is_array() ? "batches are not supported" : "parse error").dump();
        return;
    }
    if (!req.contains("id"))
    {
        status = 202; // a notification (notifications/initialized) or a response: nothing to say
        return;
    }
    const nlohmann::json id = req["id"];
    const std::string method = req.value("method", "");
    const nlohmann::json params = req.contains("params") && req["params"].is_object() ? req["params"] : nlohmann::json::object();
    nlohmann::json result;
    if (method == "initialize")
    {
        std::string version = kProtocolVersions[0];
        const std::string asked = params.value("protocolVersion", "");
        for (const char* v : kProtocolVersions)
            if (asked == v) version = v;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            instructions = m_instructions;
            if (params.contains("clientInfo") && params["clientInfo"].is_object())
                m_status.lastClient = params["clientInfo"].value("name", "") + " " + params["clientInfo"].value("version", "");
        }
        nlohmann::json caps = {{"tools", {{"listChanged", false}}}};
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_resources) caps["resources"] = {{"listChanged", false}};
        }
        result = {{"protocolVersion", version},
                  {"capabilities", caps},
                  {"serverInfo", {{"name", "samplecloud-chameleon"}, {"title", "SampleCloud Chameleon"}, {"version", SCC_VERSION}}},
                  {"instructions", instructions}};
    }
    else if (method == "ping")
        result = nlohmann::json::object();
    else if (method == "tools/list")
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        result = {{"tools", m_tools}};
    }
    else if (method == "tools/call")
        result = CallTool(params);
    else if (method == "resources/list" || method == "resources/read" || method == "resources/templates/list")
    {
        ResourceProvider provider;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            provider = m_resources;
        }
        if (!provider)
        {
            response = RpcError(id, -32601, "method not found: " + method).dump();
            return;
        }
        try
        {
            result = method == "resources/templates/list" ? nlohmann::json{{"resourceTemplates", nlohmann::json::array()}} : provider(method, params);
        }
        catch (const std::exception& e)
        {
            response = RpcError(id, -32002, e.what()).dump();
            return;
        }
    }
    else
    {
        response = RpcError(id, -32601, "method not found: " + method).dump();
        return;
    }
    response = nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// ---------------------------------------------------------------------------- start and stop

void Server::Configure(bool enabled, int port, const std::string& token)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (enabled == m_enabled && port == m_port && token == m_token && (!enabled || m_status.running)) return;
    }
    Stop();
    if (!enabled) return;

    auto http = std::make_unique<httplib::Server>();
    // The port must be ours alone. httplib's default (SO_REUSEPORT, or SO_REUSEADDR on Windows) lets a
    // second program listen on the same port, and then requests reach either one: Python's
    // http.server on 8767 answered clients with "501 Unsupported method ('POST')" while Chameleon
    // said it was running. Exclusive use makes the bind fail instead, and the settings say so.
    http->set_socket_options([](socket_t sock) {
#ifdef _WIN32
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1); // a quick restart, never a shared port
#endif
    });
    http->set_payload_max_length(kMaxBody);
    http->new_task_queue = [] { return new httplib::ThreadPool(4); };
    http->Post("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
        int status = 200;
        std::string body;
        Handle(req.body, req.get_header_value("Host"), req.get_header_value("Origin"), req.get_header_value("Authorization"), status, body);
        res.status = status;
        if (status == 401) res.set_header("WWW-Authenticate", "Bearer");
        if (!body.empty()) res.set_content(body, "application/json");
    });
    auto notHere = [](const httplib::Request&, httplib::Response& res) {
        res.status = 405;
        res.set_header("Allow", "POST");
    };
    http->Get("/mcp", notHere);
    http->Delete("/mcp", notHere);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_enabled = true;
    m_port = port;
    m_token = token;
    m_status = {};
    m_status.port = port;
    if (!http->bind_to_port("127.0.0.1", port))
    {
        m_status.error = "port " + std::to_string(port) + " is taken (another DAW running Chameleon, or another program)";
        return;
    }
    m_status.running = true;
    m_http = std::move(http);
    m_thread = std::thread([s = m_http.get()] { s->listen_after_bind(); });
}

void Server::Stop()
{
    std::unique_ptr<httplib::Server> http;
    std::thread thread;
    std::vector<std::weak_ptr<Pending>> inflight;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_enabled = false;
        m_status.running = false;
        http = std::move(m_http);
        thread = std::move(m_thread);
        m_queue.clear();
        inflight.swap(m_inflight);
    }
    // unanswered calls end now, so the request threads the stop joins are not stuck in them
    for (auto& w : inflight)
        if (auto p = w.lock()) p->Finish(ToolError("The MCP server stopped"));
    if (http) http->stop();
    if (thread.joinable()) thread.join();
}

Server::Status Server::GetStatus()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status;
}

} // namespace scc::mcp
