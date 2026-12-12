// Model Context Protocol server: lets AI agents manage torrents.
//
// Transport-agnostic: feed one JSON-RPC 2.0 message (a line) to handle() and
// write back the returned line (empty for notifications). The app serves it on
// a local control channel; `monsoon mcp` bridges that channel to stdio so any
// MCP client (Claude Desktop, Claude Code, ...) can launch Monsoon as a server.
#pragma once

#include <mutex>
#include <string>
#include <string_view>

#include "base/json.hpp"
#include "engine/client.hpp"

namespace mn::app {

class McpServer {
public:
    explicit McpServer(engine::Client& client) : client_(client) {}

    // Thread-safe. Returns the response line, or an empty string when the
    // message was a notification.
    std::string handle(std::string_view line);

private:
    Json dispatch(const std::string& method, const Json& params, bool& is_error, int& error_code);
    Json tools_list() const;
    Json call_tool(const std::string& name, const Json& args, bool& tool_error);

    engine::Client& client_;
    std::mutex mu_;
};

}  // namespace mn::app
