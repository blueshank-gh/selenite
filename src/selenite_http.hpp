#pragma once

#include "selenite_runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace selenite
{
    bool valid_http_version(const std::string& version);
    bool valid_http_method(const std::string& method);
    bool valid_http_header_name(const std::string& name);
    bool valid_http_header_value(const std::string& value);

    struct ParsedHttpUrl
    {
        std::string scheme;
        std::string host;
        int port = 0;
        bool explicit_port = false;
        std::string target = "/";
    };

    bool parse_http_url(const std::string& url, ParsedHttpUrl& out);
    std::string build_http_url(const ParsedHttpUrl& url);

    enum class HttpBodyAction
    {
        proceed,
        pause,
        abort
    };

    struct HttpRequestOptions
    {
        std::string method;
        std::string url;
        std::string body;
        std::vector<std::pair<std::string, std::string>> headers;
        std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> shared_headers;
        std::shared_ptr<const ParsedHttpUrl> parsed_url;
        std::string canonical_url;
        long timeout_ms = 30000;
        bool follow_redirects = false;
        bool safe_redirects = true;
        long max_redirects = 10;
        bool verify_tls = true;
        long max_response_bytes = 8 * 1024 * 1024;
        std::string http_version;
        std::string proxy;
        std::string ca_pem;
    };

    struct HttpResult
    {
        bool ok = false;
        int status = 0;
        std::string reason;
        std::string body;
        std::vector<std::pair<std::string, std::string>> headers;
        std::string http_version;
        std::string error_code;
        std::string error_message;
    };

    struct HttpTransfer
    {
        std::uint64_t id = 0;
        HttpRequestOptions options;
        std::function<HttpBodyAction(const char*, std::size_t)> on_body;
        std::function<void(HttpResult)> on_complete;
    };

    class HttpClient
    {
    public:
        HttpClient();
        ~HttpClient();
        HttpClient(const HttpClient&) = delete;
        HttpClient& operator=(const HttpClient&) = delete;

        bool start();
        bool submit(std::shared_ptr<HttpTransfer> transfer);
        void resume(std::uint64_t id);
        void cancel(std::uint64_t id);
        void shutdown();

    private:
        struct Impl;
        std::unique_ptr<Impl> impl;
    };

    std::shared_ptr<HttpClient> ensure_http_client(const std::shared_ptr<Runtime>& rt);
} // namespace selenite
