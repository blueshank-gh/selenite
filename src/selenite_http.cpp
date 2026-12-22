#include "selenite_http.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace selenite
{
    namespace
    {
        constexpr long k_handler_wait_ms = 30000;

        std::string lowercase_ascii(std::string value)
        {
            for (char& c : value)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return value;
        }

        bool has_control_chars(const std::string& value)
        {
            for (unsigned char c : value)
            {
                if (c < 0x20 || c == 0x7F)
                {
                    return true;
                }
            }
            return false;
        }

        std::string trim_ows(const std::string& value)
        {
            std::size_t first = 0;
            std::size_t last = value.size();
            while (first < last && (value[first] == ' ' || value[first] == '\t'))
            {
                ++first;
            }
            while (last > first && (value[last - 1] == ' ' || value[last - 1] == '\t'))
            {
                --last;
            }
            return value.substr(first, last - first);
        }

        bool curl_global_ready()
        {
            static const CURLcode result = curl_global_init(CURL_GLOBAL_DEFAULT);
            return result == CURLE_OK;
        }

        void wake_multi(CURLM* multi)
        {
#if LIBCURL_VERSION_NUM >= 0x074400
            if (multi != nullptr)
            {
                curl_multi_wakeup(multi);
            }
#else
            (void)multi;
#endif
        }

        long curl_http_version(const std::string& version)
        {
            if (version == "1.0")
            {
                return CURL_HTTP_VERSION_1_0;
            }
            if (version == "1.1")
            {
                return CURL_HTTP_VERSION_1_1;
            }
            if (version == "2")
            {
                return CURL_HTTP_VERSION_2TLS;
            }
            if (version == "2-prior-knowledge")
            {
                return CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE;
            }
#ifdef CURL_HTTP_VERSION_3
            if (version == "3")
            {
                return CURL_HTTP_VERSION_3;
            }
#endif
            return CURL_HTTP_VERSION_NONE;
        }

        std::string http_version_label(long version)
        {
            switch (version)
            {
                case CURL_HTTP_VERSION_1_0:
                    return "1.0";
                case CURL_HTTP_VERSION_1_1:
                    return "1.1";
                case CURL_HTTP_VERSION_2_0:
                    return "2";
#ifdef CURL_HTTP_VERSION_3
                case CURL_HTTP_VERSION_3:
                    return "3";
#endif
                default:
                    return "";
            }
        }

        const char* curl_error_code(CURLcode code)
        {
            switch (code)
            {
                case CURLE_OK:
                    return "ok";
                case CURLE_COULDNT_RESOLVE_HOST:
                    return "dns_error";
                case CURLE_COULDNT_RESOLVE_PROXY:
                case CURLE_COULDNT_CONNECT:
                    return "connect_error";
                case CURLE_OPERATION_TIMEDOUT:
                    return "timeout";
                case CURLE_SSL_CONNECT_ERROR:
                case CURLE_PEER_FAILED_VERIFICATION:
                case CURLE_SSL_CERTPROBLEM:
                case CURLE_SSL_CIPHER:
                case CURLE_SSL_CACERT_BADFILE:
                case CURLE_SSL_ENGINE_NOTFOUND:
                case CURLE_SSL_ENGINE_SETFAILED:
                case CURLE_USE_SSL_FAILED:
                case CURLE_SSL_SHUTDOWN_FAILED:
                case CURLE_SSL_ISSUER_ERROR:
                case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
                case CURLE_SSL_INVALIDCERTSTATUS:
                    return "tls_error";
                case CURLE_GOT_NOTHING:
                case CURLE_PARTIAL_FILE:
                    return "connection_closed";
                case CURLE_SEND_ERROR:
                case CURLE_RECV_ERROR:
                    return "io_error";
                case CURLE_UNSUPPORTED_PROTOCOL:
                case CURLE_URL_MALFORMAT:
                    return "invalid_argument";
                case CURLE_TOO_MANY_REDIRECTS:
                    return "too_many_redirects";
                case CURLE_FILESIZE_EXCEEDED:
                    return "response_too_large";
                default:
                    return "http_error";
            }
        }

        HttpResult error_result(const std::string& code, const std::string& message)
        {
            HttpResult result;
            result.ok = false;
            result.error_code = code;
            result.error_message = message;
            return result;
        }

        void parse_status_line(const std::string& line, int& status, std::string& reason)
        {
            auto space = line.find(' ');
            if (space == std::string::npos)
            {
                return;
            }
            std::size_t pos = space + 1;
            while (pos < line.size() && line[pos] == ' ')
            {
                ++pos;
            }
            if (pos + 3 > line.size())
            {
                return;
            }
            int code = 0;
            for (int i = 0; i < 3; ++i)
            {
                char c = line[pos + static_cast<std::size_t>(i)];
                if (c < '0' || c > '9')
                {
                    return;
                }
                code = code * 10 + (c - '0');
            }
            status = code;
            std::size_t rest = pos + 3;
            if (rest < line.size() && line[rest] == ' ')
            {
                ++rest;
            }
            reason = rest < line.size() ? line.substr(rest) : std::string();
        }

        using UrlParts = ParsedHttpUrl;

        std::string url_from_parts(const UrlParts& parts)
        {
            return build_http_url(parts);
        }

        bool parse_url_parts(const std::string& url, UrlParts& out)
        {
            return parse_http_url(url, out);
        }

        bool resolve_relative_url(const std::string& base_url, const std::string& location, std::string& out)
        {
            CURLU* url = curl_url();
            if (url == nullptr)
            {
                return false;
            }
            bool ok = false;
            if (curl_url_set(url, CURLUPART_URL, base_url.c_str(), 0) == CURLUE_OK)
            {
                if (curl_url_set(url, CURLUPART_URL, location.c_str(), 0) == CURLUE_OK)
                {
                    char* value = nullptr;
                    if (curl_url_get(url, CURLUPART_URL, &value, 0) == CURLUE_OK && value != nullptr)
                    {
                        out = value;
                        curl_free(value);
                        ok = true;
                    }
                }
            }
            curl_url_cleanup(url);
            return ok;
        }

        bool redirect_status(int status)
        {
            return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
        }

        bool redirect_method_is_safe(const std::string& method)
        {
            return method == "GET" || method == "HEAD";
        }

        bool same_host(const UrlParts& left, const UrlParts& right)
        {
            return left.port == right.port && lowercase_ascii(left.host) == lowercase_ascii(right.host);
        }

        bool same_origin_url(const UrlParts& left, const UrlParts& right)
        {
            return left.scheme == right.scheme && same_host(left, right);
        }

        bool safe_redirect_header(const std::string& name)
        {
            return name == "accept" || name == "accept-encoding" || name == "accept-language" || name == "content-language" || name == "content-type"
                || name == "user-agent";
        }

        void strip_cross_host_headers(std::vector<std::pair<std::string, std::string>>& headers)
        {
            headers.erase(
                std::remove_if(
                    headers.begin(), headers.end(),
                    [](const std::pair<std::string, std::string>& entry) { return !safe_redirect_header(lowercase_ascii(entry.first)); }),
                headers.end());
        }

        bool prepare_redirect(
            const UrlParts& current, const std::string& location, int status, bool safe_policy, std::string& method, std::string& body,
            std::vector<std::pair<std::string, std::string>>& headers, std::string& next_url, std::string& error_code, std::string& error_message)
        {
            if (location.empty() || has_control_chars(location))
            {
                error_code = "redirect_error";
                error_message = "redirect location is empty or invalid";
                return false;
            }
            std::string resolved;
            if (!resolve_relative_url(url_from_parts(current), location, resolved))
            {
                error_code = "redirect_error";
                error_message = "invalid redirect location";
                return false;
            }
            next_url = std::move(resolved);

            UrlParts next;
            if (!parse_url_parts(next_url, next) || (next.scheme != "http" && next.scheme != "https"))
            {
                error_code = "redirect_error";
                error_message = "redirect location is not an http or https url";
                return false;
            }

            if (current.scheme == "https" && next.scheme == "http")
            {
                error_code = "redirect_downgrade";
                error_message = "refusing https to http redirect";
                return false;
            }
            if (safe_policy && !same_host(current, next) && !redirect_method_is_safe(method))
            {
                error_code = "redirect_cross_host";
                error_message = "refusing cross-host redirect for " + method;
                return false;
            }

            if (status == 303 && !redirect_method_is_safe(method))
            {
                method = "GET";
                body.clear();
                headers.clear();
            }
            else if (!same_origin_url(current, next))
            {
                strip_cross_host_headers(headers);
            }
            return true;
        }

    } // namespace

    namespace
    {
        bool http_token_char(unsigned char c)
        {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            {
                return true;
            }
            switch (c)
            {
                case '!':
                case '#':
                case '$':
                case '%':
                case '&':
                case '\'':
                case '*':
                case '+':
                case '-':
                case '.':
                case '^':
                case '_':
                case '`':
                case '|':
                case '~':
                    return true;
                default:
                    return false;
            }
        }

        bool http_token(const std::string& value)
        {
            if (value.empty())
            {
                return false;
            }
            for (unsigned char c : value)
            {
                if (!http_token_char(c))
                {
                    return false;
                }
            }
            return true;
        }

        bool parse_port_number(const std::string& text, int& out)
        {
            if (text.empty())
            {
                return false;
            }
            long value = 0;
            for (char c : text)
            {
                if (c < '0' || c > '9')
                {
                    return false;
                }
                value = value * 10 + (c - '0');
                if (value > 65535)
                {
                    return false;
                }
            }
            if (value <= 0)
            {
                return false;
            }
            out = static_cast<int>(value);
            return true;
        }
    } // namespace

    bool valid_http_version(const std::string& version)
    {
        return version.empty() || version == "auto" || version == "1.0" || version == "1.1" || version == "2" || version == "2-prior-knowledge"
            || version == "3";
    }

    bool valid_http_method(const std::string& method)
    {
        return http_token(method);
    }

    bool valid_http_header_name(const std::string& name)
    {
        return http_token(name);
    }

    bool valid_http_header_value(const std::string& value)
    {
        for (unsigned char c : value)
        {
            if (c == 0 || c == '\r' || c == '\n' || c == 0x7F)
            {
                return false;
            }
            if (c < 0x20 && c != '\t')
            {
                return false;
            }
        }
        return true;
    }

    bool parse_http_url(const std::string& url, ParsedHttpUrl& out)
    {
        if (url.empty() || has_control_chars(url))
        {
            return false;
        }
        const auto sep = url.find("://");
        if (sep == std::string::npos || sep == 0)
        {
            return false;
        }
        std::string scheme = url.substr(0, sep);
        if (!((scheme[0] >= 'a' && scheme[0] <= 'z') || (scheme[0] >= 'A' && scheme[0] <= 'Z')))
        {
            return false;
        }
        for (unsigned char c : scheme)
        {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'))
            {
                return false;
            }
        }
        for (char& c : scheme)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }

        const std::size_t pos = sep + 3;
        const std::size_t authority_end = url.find_first_of("/?#", pos);
        const std::string authority = url.substr(pos, authority_end == std::string::npos ? std::string::npos : authority_end - pos);
        if (authority.empty() || authority.find('@') != std::string::npos)
        {
            return false;
        }

        ParsedHttpUrl parsed;
        parsed.scheme = std::move(scheme);
        std::string port_text;
        if (authority.front() == '[')
        {
            const auto close = authority.find(']');
            if (close == std::string::npos || close == 1)
            {
                return false;
            }
            parsed.host = authority.substr(1, close - 1);
            for (unsigned char c : parsed.host)
            {
                if (c < 0x21 || c == 0x7F || c == '/' || c == '?' || c == '#' || c == '[' || c == ']' || c == '@' || c == '\\')
                {
                    return false;
                }
            }
            if (close + 1 < authority.size())
            {
                if (authority[close + 1] != ':' || !parse_port_number(authority.substr(close + 2), parsed.port))
                {
                    return false;
                }
                parsed.explicit_port = true;
            }
        }
        else
        {
            const auto colon = authority.find(':');
            if (colon != std::string::npos)
            {
                if (authority.find(':', colon + 1) != std::string::npos)
                {
                    return false;
                }
                parsed.host = authority.substr(0, colon);
                port_text = authority.substr(colon + 1);
                if (!parse_port_number(port_text, parsed.port))
                {
                    return false;
                }
                parsed.explicit_port = true;
            }
            else
            {
                parsed.host = authority;
            }
            if (parsed.host.empty())
            {
                return false;
            }
            for (unsigned char c : parsed.host)
            {
                if (c <= 0x20 || c == 0x7F || c == '/' || c == '?' || c == '#' || c == '@' || c == '[' || c == ']' || c == '\\')
                {
                    return false;
                }
            }
        }

        parsed.target = authority_end == std::string::npos ? "/" : url.substr(authority_end);
        const auto hash = parsed.target.find('#');
        if (hash != std::string::npos)
        {
            parsed.target.erase(hash);
        }
        if (parsed.target.empty())
        {
            parsed.target = "/";
        }
        else if (parsed.target[0] != '/')
        {
            parsed.target.insert(parsed.target.begin(), '/');
        }
        if (parsed.explicit_port)
        {
            out = std::move(parsed);
            return true;
        }
        parsed.port = (parsed.scheme == "https" || parsed.scheme == "wss") ? 443 : 80;
        out = std::move(parsed);
        return true;
    }

    std::string build_http_url(const ParsedHttpUrl& url)
    {
        std::string text = url.scheme + "://";
        if (url.host.find(':') != std::string::npos)
        {
            text += "[" + url.host + "]";
        }
        else
        {
            text += url.host;
        }
        if (url.explicit_port)
        {
            text += ":" + std::to_string(url.port);
        }
        text += url.target;
        return text;
    }

    struct HttpClient::Impl
    {
        struct Active
        {
            std::shared_ptr<HttpTransfer> transfer;
            CURL* easy = nullptr;
            curl_slist* headers = nullptr;
            bool attached = false;
            UrlParts current;
            std::string current_url;
            std::string method;
            std::string body;
            std::vector<std::pair<std::string, std::string>> request_headers;
            std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> shared_request_headers;
            long redirects = 0;
            int status = 0;
            std::string reason;
            std::string location;
            std::string http_version;
            std::vector<std::pair<std::string, std::string>> response_headers;
            std::string response_body;
            std::size_t body_bytes = 0;
            std::string abort_code;
            std::string abort_message;
            long timeout_ms = 0;
            std::chrono::steady_clock::time_point last_activity;
            bool paused = false;
            std::chrono::steady_clock::time_point paused_at;
#if LIBCURL_VERSION_NUM >= 0x074D00
            curl_blob ca_blob{};
#endif
        };

        enum class CommandKind
        {
            submit,
            resume,
            cancel
        };

        struct Command
        {
            CommandKind kind = CommandKind::submit;
            std::uint64_t id = 0;
            std::shared_ptr<HttpTransfer> transfer;
        };

        CURLM* multi = nullptr;
        std::thread thread;
        std::mutex mutex;
        std::mutex start_mutex;
        std::mutex shutdown_mutex;
        std::vector<Command> commands;
        std::unordered_map<std::uint64_t, std::unique_ptr<Active>> active;
        std::vector<CURL*> easy_pool;
        std::atomic<bool> stopping{ false };
        std::atomic<bool> started{ false };

        static std::size_t write_callback(char* ptr, std::size_t size, std::size_t nmemb, void* userdata);
        static std::size_t header_callback(char* buffer, std::size_t size, std::size_t nitems, void* userdata);

        void worker();
        void process_commands();
        void process_multi_info();
        void begin_hop(Active& a);
        void handle_done(Active& a, CURLcode code);
        void detach_active(Active& a);
        void finish(Active& a, HttpResult result);
        void complete_transfer(const std::shared_ptr<HttpTransfer>& transfer, HttpResult result);
        void check_timeouts(std::chrono::steady_clock::time_point now);
        long next_timeout_wait_ms(std::chrono::steady_clock::time_point now);
        void cleanup_active();
    };

    std::size_t HttpClient::Impl::write_callback(char* ptr, std::size_t size, std::size_t nmemb, void* userdata)
    {
        Active& a = *static_cast<Active*>(userdata);
        try
        {
            const std::size_t len = size * nmemb;
            if (len == 0)
            {
                return 0;
            }
            a.last_activity = std::chrono::steady_clock::now();
            if (!a.abort_code.empty())
            {
                return 0;
            }

            const HttpRequestOptions& options = a.transfer->options;
            if (options.follow_redirects && redirect_status(a.status) && !a.location.empty())
            {
                return len;
            }
            if (options.max_response_bytes > 0 && a.body_bytes + len > static_cast<std::size_t>(options.max_response_bytes))
            {
                a.abort_code = "response_too_large";
                a.abort_message = "response body exceeded max_response_bytes";
                return 0;
            }
            a.body_bytes += len;

            if (a.transfer->on_body)
            {
                HttpBodyAction action = a.transfer->on_body(ptr, len);
                if (action == HttpBodyAction::abort)
                {
                    a.abort_code = "cancelled";
                    a.abort_message = "transfer aborted";
                    return 0;
                }
                if (action == HttpBodyAction::pause)
                {
                    a.paused = true;
                    a.paused_at = std::chrono::steady_clock::now();
                    if (a.easy != nullptr)
                    {
                        curl_easy_pause(a.easy, CURLPAUSE_RECV);
                    }
                    return len;
                }
                return len;
            }

            a.response_body.append(ptr, len);
            return len;
        }
        catch (...)
        {
            a.abort_code = "http_error";
            a.abort_message = "response callback failed";
            return 0;
        }
    }

    std::size_t HttpClient::Impl::header_callback(char* buffer, std::size_t size, std::size_t nitems, void* userdata)
    {
        Active& a = *static_cast<Active*>(userdata);
        try
        {
            const std::size_t len = size * nitems;
            if (len > 0)
            {
                a.last_activity = std::chrono::steady_clock::now();
            }
            std::string line(buffer, len);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            {
                line.pop_back();
            }
            if (line.empty())
            {
                return len;
            }
            if (line.size() >= 5 && line.compare(0, 5, "HTTP/") == 0)
            {
                int status = 0;
                std::string reason;
                parse_status_line(line, status, reason);
                if (status > 0)
                {
                    a.status = status;
                    a.reason = std::move(reason);
                    a.response_headers.clear();
                    a.location.clear();
                }
                return len;
            }

            auto colon = line.find(':');
            if (colon == std::string::npos)
            {
                return len;
            }
            std::string name = lowercase_ascii(trim_ows(line.substr(0, colon)));
            std::string value = trim_ows(line.substr(colon + 1));
            if (name.empty())
            {
                return len;
            }
            if (name == "location")
            {
                a.location = value;
            }
            a.response_headers.emplace_back(std::move(name), std::move(value));
            return len;
        }
        catch (...)
        {
            return 0;
        }
    }

    void HttpClient::Impl::detach_active(Active& a)
    {
        if (a.easy != nullptr)
        {
            if (a.attached && multi != nullptr)
            {
                curl_multi_remove_handle(multi, a.easy);
            }
            a.attached = false;
            curl_easy_reset(a.easy);
            if (easy_pool.size() < 32)
            {
                easy_pool.push_back(a.easy);
            }
            else
            {
                curl_easy_cleanup(a.easy);
            }
            a.easy = nullptr;
        }
        if (a.headers != nullptr)
        {
            curl_slist_free_all(a.headers);
            a.headers = nullptr;
        }
    }

    void HttpClient::Impl::complete_transfer(const std::shared_ptr<HttpTransfer>& transfer, HttpResult result)
    {
        if (transfer && transfer->on_complete)
        {
            transfer->on_complete(std::move(result));
        }
    }

    void HttpClient::Impl::finish(Active& a, HttpResult result)
    {
        const std::uint64_t id = a.transfer ? a.transfer->id : 0;
        std::shared_ptr<HttpTransfer> transfer = a.transfer;
        detach_active(a);
        active.erase(id);
        complete_transfer(transfer, std::move(result));
    }

    void HttpClient::Impl::begin_hop(Active& a)
    {
        detach_active(a);
        a.status = 0;
        a.reason.clear();
        a.location.clear();
        a.http_version.clear();
        a.response_headers.clear();
        a.response_body.clear();
        a.body_bytes = 0;
        a.abort_code.clear();
        a.abort_message.clear();
        a.paused = false;
        const HttpRequestOptions& options = a.transfer->options;
        a.timeout_ms = options.timeout_ms;
        a.last_activity = std::chrono::steady_clock::now();

        CURL* easy = nullptr;
        if (!easy_pool.empty())
        {
            easy = easy_pool.back();
            easy_pool.pop_back();
        }
        else
        {
            easy = curl_easy_init();
        }
        if (easy == nullptr)
        {
            finish(a, error_result("http_error", "failed to create curl handle"));
            return;
        }
        a.easy = easy;

        curl_easy_setopt(easy, CURLOPT_URL, a.current_url.c_str());
        curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(easy, CURLOPT_PATH_AS_IS, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(easy, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &Impl::write_callback);
        curl_easy_setopt(easy, CURLOPT_WRITEDATA, &a);
        curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, &Impl::header_callback);
        curl_easy_setopt(easy, CURLOPT_HEADERDATA, &a);
        curl_easy_setopt(easy, CURLOPT_PRIVATE, &a);
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, options.verify_tls ? 1L : 0L);
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, options.verify_tls ? 2L : 0L);
        curl_easy_setopt(easy, CURLOPT_PROXY, options.proxy.c_str());
#if LIBCURL_VERSION_NUM >= 0x073600
        curl_easy_setopt(easy, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
#endif
        if (!options.ca_pem.empty())
        {
#if LIBCURL_VERSION_NUM >= 0x074D00
            a.ca_blob.data = const_cast<char*>(options.ca_pem.data());
            a.ca_blob.len = options.ca_pem.size();
            a.ca_blob.flags = CURL_BLOB_COPY;
            curl_easy_setopt(easy, CURLOPT_CAINFO_BLOB, &a.ca_blob);
#else
            finish(a, error_result("tls_error", "inline ca_pem requires libcurl 7.77 or newer"));
            return;
#endif
        }
        if (!options.http_version.empty() && options.http_version != "auto")
        {
            curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, curl_http_version(options.http_version));
        }
        if (options.timeout_ms > 0)
        {
            curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, options.timeout_ms);
        }

        if (a.method == "HEAD")
        {
            curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
        }
        else if (a.method == "POST")
        {
            curl_easy_setopt(easy, CURLOPT_POST, 1L);
            curl_easy_setopt(easy, CURLOPT_POSTFIELDS, a.body.data());
            curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(a.body.size()));
        }
        else if (!(a.method == "GET" && a.body.empty()))
        {
            curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, a.method.c_str());
            if (!a.body.empty())
            {
                curl_easy_setopt(easy, CURLOPT_POSTFIELDS, a.body.data());
                curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(a.body.size()));
            }
        }

        const auto& request_headers = a.shared_request_headers ? *a.shared_request_headers : a.request_headers;
        bool has_expect = false;
        for (const auto& entry : request_headers)
        {
            std::string line = entry.first + ": " + entry.second;
            a.headers = curl_slist_append(a.headers, line.c_str());
            if (entry.first.size() == 6)
            {
                const char* name = entry.first.c_str();
                has_expect = (name[0] | 0x20) == 'e' && (name[1] | 0x20) == 'x' && (name[2] | 0x20) == 'p' && (name[3] | 0x20) == 'e'
                    && (name[4] | 0x20) == 'c' && (name[5] | 0x20) == 't';
            }
            if (has_expect)
            {
                break;
            }
        }
        if (!has_expect)
        {
            a.headers = curl_slist_append(a.headers, "Expect:");
        }
        curl_easy_setopt(easy, CURLOPT_HTTPHEADER, a.headers);

        CURLMcode code = curl_multi_add_handle(multi, easy);
        if (code != CURLM_OK)
        {
            finish(a, error_result("http_error", curl_multi_strerror(code)));
            return;
        }
        a.attached = true;
    }

    void HttpClient::Impl::process_commands()
    {
        std::vector<Command> local;
        {
            std::lock_guard<std::mutex> lock(mutex);
            local.swap(commands);
        }
        for (auto& command : local)
        {
            if (stopping.load())
            {
                return;
            }
            if (command.kind == CommandKind::submit)
            {
                std::shared_ptr<HttpTransfer> transfer = std::move(command.transfer);
                if (!transfer)
                {
                    continue;
                }
                Active candidate;
                candidate.transfer = transfer;
                candidate.method = std::move(transfer->options.method);
                if (candidate.method.empty())
                {
                    candidate.method = "GET";
                }
                candidate.body = std::move(transfer->options.body);
                if (transfer->options.shared_headers)
                {
                    candidate.shared_request_headers = std::move(transfer->options.shared_headers);
                }
                else
                {
                    candidate.request_headers = std::move(transfer->options.headers);
                }
                if (!valid_http_method(candidate.method))
                {
                    complete_transfer(transfer, error_result("invalid_argument", "invalid http method"));
                    continue;
                }
                const auto& request_headers = candidate.shared_request_headers ? *candidate.shared_request_headers : candidate.request_headers;
                bool valid_headers = true;
                for (const auto& entry : request_headers)
                {
                    if (!valid_http_header_name(entry.first) || !valid_http_header_value(entry.second))
                    {
                        valid_headers = false;
                        break;
                    }
                }
                if (!valid_headers)
                {
                    complete_transfer(transfer, error_result("invalid_argument", "invalid http header"));
                    continue;
                }

                UrlParts parts;
                if (transfer->options.parsed_url)
                {
                    parts = *transfer->options.parsed_url;
                }
                else if (!parse_url_parts(transfer->options.url, parts))
                {
                    complete_transfer(transfer, error_result("invalid_argument", "invalid url"));
                    continue;
                }
                if (parts.scheme != "http" && parts.scheme != "https")
                {
                    complete_transfer(transfer, error_result("invalid_argument", "invalid url"));
                    continue;
                }
#if !SELENITE_ENABLE_TLS
                if (parts.scheme == "https")
                {
                    complete_transfer(transfer, error_result("tls_unavailable", "https requires a build with TLS support"));
                    continue;
                }
#endif
                candidate.current = parts;
                candidate.current_url = transfer->options.canonical_url.empty() ? url_from_parts(parts) : transfer->options.canonical_url;
                const std::uint64_t id = transfer->id;
                auto& slot = active[id];
                slot = std::make_unique<Active>(std::move(candidate));
                begin_hop(*slot);
            }
            else if (command.kind == CommandKind::resume)
            {
                auto it = active.find(command.id);
                if (it != active.end() && it->second->paused && it->second->easy != nullptr)
                {
                    it->second->paused = false;
                    it->second->last_activity = std::chrono::steady_clock::now();
                    curl_easy_pause(it->second->easy, CURLPAUSE_CONT);
                }
            }
            else if (command.kind == CommandKind::cancel)
            {
                auto it = active.find(command.id);
                if (it != active.end())
                {
                    detach_active(*it->second);
                    active.erase(it);
                }
            }
        }
    }

    void HttpClient::Impl::handle_done(Active& a, CURLcode code)
    {
        long http_version = 0;
        long response_code = 0;
        if (a.easy != nullptr)
        {
            curl_easy_getinfo(a.easy, CURLINFO_HTTP_VERSION, &http_version);
            curl_easy_getinfo(a.easy, CURLINFO_RESPONSE_CODE, &response_code);
            a.http_version = http_version_label(http_version);
        }
        detach_active(a);

        if (!a.abort_code.empty())
        {
            finish(a, error_result(a.abort_code, a.abort_message));
            return;
        }
        if (code != CURLE_OK)
        {
            finish(a, error_result(curl_error_code(code), curl_easy_strerror(code)));
            return;
        }
        if (a.status == 0 && response_code > 0)
        {
            a.status = static_cast<int>(response_code);
        }

        const HttpRequestOptions& options = a.transfer->options;
        if (options.follow_redirects && redirect_status(a.status) && !a.location.empty())
        {
            if (a.redirects >= options.max_redirects)
            {
                finish(a, error_result("too_many_redirects", "maximum redirect count exceeded"));
                return;
            }
            std::string next_url;
            std::string redirect_error_code;
            std::string redirect_error_message;
            if (!prepare_redirect(
                    a.current, a.location, a.status, options.safe_redirects, a.method, a.body, a.request_headers, next_url, redirect_error_code,
                    redirect_error_message))
            {
                finish(a, error_result(redirect_error_code, redirect_error_message));
                return;
            }
            UrlParts next;
            if (!parse_url_parts(next_url, next) || (next.scheme != "http" && next.scheme != "https"))
            {
                finish(a, error_result("redirect_error", "invalid redirect url"));
                return;
            }
#if !SELENITE_ENABLE_TLS
            if (next.scheme == "https")
            {
                finish(a, error_result("tls_unavailable", "https requires a build with TLS support"));
                return;
            }
#endif
            a.current = std::move(next);
            a.current_url = url_from_parts(a.current);
            ++a.redirects;
            begin_hop(a);
            return;
        }

        HttpResult result;
        result.ok = true;
        result.status = a.status;
        result.reason = std::move(a.reason);
        result.body = std::move(a.response_body);
        result.headers = std::move(a.response_headers);
        result.http_version = std::move(a.http_version);
        finish(a, std::move(result));
    }

    void HttpClient::Impl::process_multi_info()
    {
        int queued = 0;
        while (CURLMsg* message = curl_multi_info_read(multi, &queued))
        {
            if (message->msg != CURLMSG_DONE)
            {
                continue;
            }
            void* private_data = nullptr;
            curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &private_data);
            Active* a = static_cast<Active*>(private_data);
            if (a == nullptr)
            {
                continue;
            }
            handle_done(*a, message->data.result);
        }
    }

    void HttpClient::Impl::check_timeouts(std::chrono::steady_clock::time_point now)
    {
        std::vector<std::uint64_t> expired;
        for (const auto& entry : active)
        {
            const Active& a = *entry.second;
            if (a.paused)
            {
                const long wait_ms = a.timeout_ms > 0 ? a.timeout_ms : k_handler_wait_ms;
                if (now - a.paused_at > std::chrono::milliseconds(wait_ms))
                {
                    expired.push_back(entry.first);
                }
            }
            else if (a.timeout_ms > 0 && now - a.last_activity > std::chrono::milliseconds(a.timeout_ms))
            {
                expired.push_back(entry.first);
            }
        }
        for (std::uint64_t id : expired)
        {
            auto it = active.find(id);
            if (it != active.end())
            {
                finish(*it->second, error_result("timeout", "operation timed out"));
            }
        }
    }

    long HttpClient::Impl::next_timeout_wait_ms(std::chrono::steady_clock::time_point now)
    {
        long wait_ms = 1000;
        for (const auto& entry : active)
        {
            const Active& a = *entry.second;
            std::chrono::steady_clock::time_point deadline;
            bool has_deadline = false;
            if (a.paused)
            {
                const long wait = a.timeout_ms > 0 ? a.timeout_ms : k_handler_wait_ms;
                deadline = a.paused_at + std::chrono::milliseconds(wait);
                has_deadline = true;
            }
            else if (a.timeout_ms > 0)
            {
                deadline = a.last_activity + std::chrono::milliseconds(a.timeout_ms);
                has_deadline = true;
            }
            if (has_deadline)
            {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                if (remaining <= 0)
                {
                    return 0;
                }
                if (remaining < wait_ms)
                {
                    wait_ms = static_cast<long>(remaining);
                }
            }
        }
        return wait_ms;
    }

    void HttpClient::Impl::cleanup_active()
    {
        for (auto& entry : active)
        {
            detach_active(*entry.second);
        }
        active.clear();
        for (CURL* easy : easy_pool)
        {
            curl_easy_cleanup(easy);
        }
        easy_pool.clear();
        std::lock_guard<std::mutex> lock(mutex);
        commands.clear();
    }

    void HttpClient::Impl::worker()
    {
        try
        {
            while (!stopping.load())
            {
                process_commands();
                if (stopping.load())
                {
                    break;
                }

                int running = 0;
                CURLMcode code = CURLM_OK;
                do
                {
                    code = curl_multi_perform(multi, &running);
                } while (code == CURLM_CALL_MULTI_PERFORM);
                (void)code;

                process_multi_info();
                const auto now = std::chrono::steady_clock::now();
                check_timeouts(now);

                long wait_ms = next_timeout_wait_ms(now);
                long curl_timeout = -1;
                if (curl_multi_timeout(multi, &curl_timeout) == CURLM_OK && curl_timeout >= 0 && curl_timeout < wait_ms)
                {
                    wait_ms = curl_timeout;
                }
                if (wait_ms < 0)
                {
                    wait_ms = 0;
                }
                curl_multi_poll(multi, nullptr, 0, static_cast<int>(wait_ms), nullptr);
            }
        }
        catch (...)
        {
            stopping.store(true);
        }
        cleanup_active();
    }

    HttpClient::HttpClient()
        : impl(std::make_unique<Impl>())
    {
    }

    HttpClient::~HttpClient()
    {
        shutdown();
    }

    bool HttpClient::start()
    {
        std::lock_guard<std::mutex> lock(impl->start_mutex);
        if (impl->started.load())
        {
            return true;
        }
        if (!curl_global_ready())
        {
            return false;
        }
        impl->multi = curl_multi_init();
        if (impl->multi == nullptr)
        {
            return false;
        }
        try
        {
            Impl* self = impl.get();
            impl->thread = std::thread([self]() { self->worker(); });
        }
        catch (...)
        {
            curl_multi_cleanup(impl->multi);
            impl->multi = nullptr;
            return false;
        }
        impl->started.store(true);
        return true;
    }

    bool HttpClient::submit(std::shared_ptr<HttpTransfer> transfer)
    {
        if (!impl || !transfer)
        {
            return false;
        }
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (!impl->started.load() || impl->stopping.load())
        {
            return false;
        }
        Impl::Command command;
        command.kind = Impl::CommandKind::submit;
        command.id = transfer->id;
        command.transfer = std::move(transfer);
        impl->commands.push_back(std::move(command));
        wake_multi(impl->multi);
        return true;
    }

    void HttpClient::resume(std::uint64_t id)
    {
        if (!impl)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (!impl->started.load() || impl->stopping.load())
        {
            return;
        }
        Impl::Command command;
        command.kind = Impl::CommandKind::resume;
        command.id = id;
        impl->commands.push_back(std::move(command));
        wake_multi(impl->multi);
    }

    void HttpClient::cancel(std::uint64_t id)
    {
        if (!impl)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (!impl->started.load() || impl->stopping.load())
        {
            return;
        }
        Impl::Command command;
        command.kind = Impl::CommandKind::cancel;
        command.id = id;
        impl->commands.push_back(std::move(command));
        wake_multi(impl->multi);
    }

    void HttpClient::shutdown()
    {
        if (!impl)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(impl->shutdown_mutex);
        {
            std::lock_guard<std::mutex> command_lock(impl->mutex);
            impl->stopping.store(true);
            if (impl->started.load())
            {
                wake_multi(impl->multi);
            }
        }
        if (impl->thread.joinable() && impl->thread.get_id() != std::this_thread::get_id())
        {
            impl->thread.join();
        }
        if (impl->multi != nullptr)
        {
            curl_multi_cleanup(impl->multi);
            impl->multi = nullptr;
        }
        impl->started.store(false);
    }

    std::shared_ptr<HttpClient> ensure_http_client(const std::shared_ptr<Runtime>& rt)
    {
        if (!rt)
        {
            return nullptr;
        }
        if (!rt->http_client)
        {
            auto client = std::make_shared<HttpClient>();
            if (!client->start())
            {
                return nullptr;
            }
            rt->http_client = client;
        }
        return rt->http_client;
    }
} // namespace selenite
