#include "selenite_socket_stream.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <utility>

#if SELENITE_ENABLE_TLS
    #include <openssl/crypto.h>
    #include <openssl/err.h>
    #include <openssl/evp.h>
    #include <openssl/x509.h>
    #ifdef _WIN32
        #ifndef WIN32_LEAN_AND_MEAN
            #define WIN32_LEAN_AND_MEAN
        #endif
        #ifndef NOMINMAX
            #define NOMINMAX
        #endif
        #include <windows.h>
        #include <wincrypt.h>
    #endif
#endif

namespace selenite
{
#if SELENITE_ENABLE_TLS
    namespace
    {
        constexpr std::size_t k_tls_alloc_header = 16;
        constexpr std::size_t k_tls_size_classes[] = { 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192 };
        constexpr std::size_t k_tls_class_count = sizeof(k_tls_size_classes) / sizeof(k_tls_size_classes[0]);
        constexpr std::size_t k_tls_max_free_per_class = 256;

        struct TlsBlockHeader
        {
            std::uint64_t size;
            std::uint64_t class_index;
        };

        static_assert(sizeof(TlsBlockHeader) == k_tls_alloc_header);

        thread_local void* g_tls_free_heads[k_tls_class_count] = {};
        thread_local std::size_t g_tls_free_counts[k_tls_class_count] = {};
        thread_local bool g_tls_pool_alive = true;

        struct TlsPoolGuard
        {
            ~TlsPoolGuard()
            {
                g_tls_pool_alive = false;
                for (std::size_t index = 0; index < k_tls_class_count; ++index)
                {
                    void* node = g_tls_free_heads[index];
                    while (node != nullptr)
                    {
                        void* next = *static_cast<void**>(node);
                        std::free(static_cast<char*>(node) - k_tls_alloc_header);
                        node = next;
                    }
                    g_tls_free_heads[index] = nullptr;
                    g_tls_free_counts[index] = 0;
                }
            }
        };

        thread_local TlsPoolGuard g_tls_pool_guard;

        std::size_t tls_size_class(std::size_t size)
        {
            for (std::size_t index = 0; index < k_tls_class_count; ++index)
            {
                if (size <= k_tls_size_classes[index])
                {
                    return index;
                }
            }
            return k_tls_class_count;
        }

        void* tls_alloc(std::size_t size, const char*, int)
        {
            if (size == 0)
            {
                size = 1;
            }
            const std::size_t cls = tls_size_class(size);
            if (cls >= k_tls_class_count)
            {
                auto* header = static_cast<TlsBlockHeader*>(std::malloc(size + k_tls_alloc_header));
                if (header == nullptr)
                {
                    return nullptr;
                }
                header->size = static_cast<std::uint64_t>(size);
                header->class_index = k_tls_class_count;
                return reinterpret_cast<char*>(header) + k_tls_alloc_header;
            }
            void* payload = nullptr;
            if (g_tls_pool_alive && g_tls_free_heads[cls] != nullptr)
            {
                payload = g_tls_free_heads[cls];
                g_tls_free_heads[cls] = *static_cast<void**>(payload);
                --g_tls_free_counts[cls];
            }
            else
            {
                void* block = std::malloc(k_tls_size_classes[cls] + k_tls_alloc_header);
                if (block == nullptr)
                {
                    return nullptr;
                }
                payload = static_cast<char*>(block) + k_tls_alloc_header;
            }
            auto* header = reinterpret_cast<TlsBlockHeader*>(static_cast<char*>(payload) - k_tls_alloc_header);
            header->size = static_cast<std::uint64_t>(size);
            header->class_index = cls;
            return payload;
        }

        void tls_free(void* pointer, const char*, int)
        {
            if (pointer == nullptr)
            {
                return;
            }
            auto* header = reinterpret_cast<TlsBlockHeader*>(static_cast<char*>(pointer) - k_tls_alloc_header);
            const std::size_t cls = static_cast<std::size_t>(header->class_index);
            if (cls >= k_tls_class_count || !g_tls_pool_alive)
            {
                std::free(header);
                return;
            }
            if (g_tls_free_counts[cls] >= k_tls_max_free_per_class)
            {
                std::free(header);
                return;
            }
            *static_cast<void**>(pointer) = g_tls_free_heads[cls];
            g_tls_free_heads[cls] = pointer;
            ++g_tls_free_counts[cls];
        }

        void* tls_realloc(void* pointer, std::size_t size, const char* file, int line)
        {
            if (pointer == nullptr)
            {
                return tls_alloc(size, file, line);
            }
            if (size == 0)
            {
                tls_free(pointer, file, line);
                return nullptr;
            }
            auto* header = reinterpret_cast<TlsBlockHeader*>(static_cast<char*>(pointer) - k_tls_alloc_header);
            const std::size_t old_size = static_cast<std::size_t>(header->size);
            const std::size_t old_cls = static_cast<std::size_t>(header->class_index);
            const std::size_t new_cls = tls_size_class(size);
            if (old_cls == new_cls && new_cls < k_tls_class_count)
            {
                header->size = static_cast<std::uint64_t>(size);
                return pointer;
            }
            if (old_cls >= k_tls_class_count && new_cls >= k_tls_class_count)
            {
                auto* grown = static_cast<TlsBlockHeader*>(std::realloc(header, size + k_tls_alloc_header));
                if (grown == nullptr)
                {
                    return nullptr;
                }
                grown->size = static_cast<std::uint64_t>(size);
                grown->class_index = k_tls_class_count;
                return reinterpret_cast<char*>(grown) + k_tls_alloc_header;
            }
            void* next = tls_alloc(size, file, line);
            if (next == nullptr)
            {
                return nullptr;
            }
            std::memcpy(next, pointer, old_size < size ? old_size : size);
            tls_free(pointer, file, line);
            return next;
        }

        const bool g_tls_allocator_installed = CRYPTO_set_mem_functions(&tls_alloc, &tls_realloc, &tls_free) == 1;

        int select_alpn(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen, void* arg)
        {
            const auto* server_wire = static_cast<const std::string*>(arg);
            if (!server_wire || server_wire->empty())
            {
                return SSL_TLSEXT_ERR_NOACK;
            }
            const auto* server = reinterpret_cast<const unsigned char*>(server_wire->data());
            const auto* server_end = server + server_wire->size();
            while (server < server_end)
            {
                unsigned int server_len = *server++;
                if (server_len == 0 || server + server_len > server_end)
                {
                    break;
                }
                const unsigned char* client = in;
                const unsigned char* client_end = in + inlen;
                while (client < client_end)
                {
                    unsigned int client_len = *client++;
                    if (client_len == 0 || client + client_len > client_end)
                    {
                        break;
                    }
                    if (server_len == client_len && std::equal(server, server + server_len, client))
                    {
                        *out = server;
                        *outlen = static_cast<unsigned char>(server_len);
                        return SSL_TLSEXT_ERR_OK;
                    }
                    client += client_len;
                }
                server += server_len;
            }
            return SSL_TLSEXT_ERR_NOACK;
        }

        void free_alpn_wire(void*, void* ptr, CRYPTO_EX_DATA*, int, long, void*)
        {
            delete static_cast<std::string*>(ptr);
        }

        int alpn_wire_index()
        {
            static const int index = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, &free_alpn_wire);
            return index;
        }
    } // namespace

    std::vector<std::string> server_alpn_protocols()
    {
    #if SELENITE_ENABLE_HTTP2
        return { "h2", "http/1.1" };
    #else
        return { "http/1.1" };
    #endif
    }

    std::shared_ptr<asio::ssl::context> make_server_tls_context(
        const std::string& cert_pem, const std::string& key_pem, const std::vector<std::string>& alpn_protocols, std::string& error_code)
    {
        try
        {
            if (cert_pem.empty() || key_pem.empty())
            {
                error_code = "tls_error";
                return nullptr;
            }
            std::string alpn_wire;
            for (const auto& protocol : alpn_protocols)
            {
                if (protocol.empty() || protocol.size() > 255)
                {
                    error_code = "tls_error";
                    return nullptr;
                }
                alpn_wire.push_back(static_cast<char>(protocol.size()));
                alpn_wire.append(protocol);
            }
            auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_server);
            context->set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1 | asio::ssl::context::single_dh_use);
            context->use_certificate_chain(asio::buffer(cert_pem.data(), cert_pem.size()));
            context->use_private_key(asio::buffer(key_pem.data(), key_pem.size()), asio::ssl::context::pem);
            if (!alpn_wire.empty())
            {
                int index = alpn_wire_index();
                if (index < 0)
                {
                    error_code = "tls_error";
                    return nullptr;
                }
                auto* wire = new std::string(std::move(alpn_wire));
                if (SSL_CTX_set_ex_data(context->native_handle(), index, wire) != 1)
                {
                    delete wire;
                    error_code = "tls_error";
                    return nullptr;
                }
                SSL_CTX_set_alpn_select_cb(context->native_handle(), &select_alpn, wire);
            }
            return context;
        }
        catch (const std::exception&)
        {
            error_code = "tls_error";
            return nullptr;
        }
    }

    #ifdef _WIN32
    namespace
    {
        bool add_windows_cert_store(asio::ssl::context& context, DWORD location, LPCWSTR store_name)
        {
            HCERTSTORE store = CertOpenStore(
                CERT_STORE_PROV_SYSTEM_W, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, location | CERT_STORE_READONLY_FLAG, store_name);
            if (store == nullptr)
            {
                return false;
            }
            X509_STORE* x509_store = SSL_CTX_get_cert_store(context.native_handle());
            if (x509_store == nullptr)
            {
                CertCloseStore(store, 0);
                return false;
            }
            PCCERT_CONTEXT cert_context = nullptr;
            while ((cert_context = CertEnumCertificatesInStore(store, cert_context)) != nullptr)
            {
                if (cert_context->pbCertEncoded == nullptr || cert_context->cbCertEncoded == 0)
                {
                    continue;
                }
                const unsigned char* der = cert_context->pbCertEncoded;
                X509* cert = d2i_X509(nullptr, &der, static_cast<long>(cert_context->cbCertEncoded));
                if (cert != nullptr)
                {
                    if (X509_STORE_add_cert(x509_store, cert) != 1)
                    {
                        ERR_clear_error();
                    }
                    X509_free(cert);
                }
                else
                {
                    ERR_clear_error();
                }
            }
            CertCloseStore(store, 0);
            ERR_clear_error();
            return true;
        }
    } // namespace
    #endif

    void configure_client_tls_trust(asio::ssl::context& context, const std::string& ca_pem, std::string& error_code)
    {
        error_code.clear();
        if (!ca_pem.empty())
        {
            asio::error_code ec;
            context.add_certificate_authority(asio::buffer(ca_pem.data(), ca_pem.size()), ec);
            if (ec)
            {
                error_code = "tls_error";
            }
            return;
        }
        asio::error_code ec;
        context.set_default_verify_paths(ec);
    #ifdef _WIN32
        (void)ec;
        bool loaded = false;
        loaded = add_windows_cert_store(context, CERT_SYSTEM_STORE_CURRENT_USER, L"ROOT") || loaded;
        loaded = add_windows_cert_store(context, CERT_SYSTEM_STORE_LOCAL_MACHINE, L"ROOT") || loaded;
        loaded = add_windows_cert_store(context, CERT_SYSTEM_STORE_CURRENT_USER, L"CA") || loaded;
        loaded = add_windows_cert_store(context, CERT_SYSTEM_STORE_LOCAL_MACHINE, L"CA") || loaded;
        if (!loaded)
        {
            error_code = "tls_error";
        }
    #else
        if (ec)
        {
            error_code = "tls_error";
        }
    #endif
    }

    namespace
    {
        int on_new_session_cb(SSL* ssl, SSL_SESSION* session);
    }

    std::shared_ptr<asio::ssl::context> make_client_tls_context(
        bool verify_tls, const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem, std::string& error_code,
        const std::vector<std::string>& alpn_protocols)
    {
        try
        {
            if (cert_pem.empty() != key_pem.empty())
            {
                error_code = "tls_error";
                return nullptr;
            }
            auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);
            context->set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1);
            if (!verify_tls)
            {
                context->set_verify_mode(asio::ssl::verify_none);
            }
            else
            {
                context->set_verify_mode(asio::ssl::verify_peer);
                configure_client_tls_trust(*context, ca_pem, error_code);
                if (!error_code.empty())
                {
                    return nullptr;
                }
            }
            if (!cert_pem.empty())
            {
                context->use_certificate_chain(asio::buffer(cert_pem.data(), cert_pem.size()));
                context->use_private_key(asio::buffer(key_pem.data(), key_pem.size()), asio::ssl::context::pem);
            }
            if (!alpn_protocols.empty())
            {
                std::string wire;
                for (const auto& protocol : alpn_protocols)
                {
                    if (protocol.empty() || protocol.size() > 255)
                    {
                        error_code = "tls_error";
                        return nullptr;
                    }
                    wire.push_back(static_cast<char>(protocol.size()));
                    wire += protocol;
                }
                if (SSL_CTX_set_alpn_protos(
                        context->native_handle(), reinterpret_cast<const unsigned char*>(wire.data()), static_cast<unsigned int>(wire.size()))
                    != 0)
                {
                    error_code = "tls_error";
                    return nullptr;
                }
            }
            SSL_CTX_set_session_cache_mode(context->native_handle(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
            SSL_CTX_sess_set_new_cb(context->native_handle(), &on_new_session_cb);
            return context;
        }
        catch (const std::exception&)
        {
            error_code = "tls_error";
            return nullptr;
        }
    }

    namespace
    {
        int tls_session_ex_index()
        {
            static const int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
            return index;
        }

        int on_new_session_cb(SSL* ssl, SSL_SESSION* session)
        {
            if (ssl == nullptr || session == nullptr || !SSL_SESSION_is_resumable(session))
            {
                return 0;
            }
            auto* slot = static_cast<ClientTlsSession*>(SSL_get_ex_data(ssl, tls_session_ex_index()));
            if (slot == nullptr)
            {
                return 0;
            }
            SSL_SESSION_up_ref(session);
            slot->store(session);
            return 0;
        }

        std::string client_tls_cache_key(
            bool verify_tls, const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem,
            const std::vector<std::string>& alpn_protocols)
        {
            unsigned char digest[EVP_MAX_MD_SIZE];
            unsigned int digest_length = 0;
            EVP_MD_CTX* ctx = EVP_MD_CTX_new();
            const char version[] = "selenite-tls-v1";
            EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
            EVP_DigestUpdate(ctx, version, sizeof(version));
            const unsigned char verify_byte = verify_tls ? 1 : 0;
            EVP_DigestUpdate(ctx, &verify_byte, 1);
            auto feed = [ctx](const std::string& value) {
                const std::uint32_t length = static_cast<std::uint32_t>(value.size());
                EVP_DigestUpdate(ctx, &length, sizeof(length));
                if (length != 0)
                {
                    EVP_DigestUpdate(ctx, value.data(), length);
                }
            };
            feed(ca_pem);
            feed(cert_pem);
            feed(key_pem);
            const std::uint32_t alpn_count = static_cast<std::uint32_t>(alpn_protocols.size());
            EVP_DigestUpdate(ctx, &alpn_count, sizeof(alpn_count));
            for (const auto& protocol : alpn_protocols)
            {
                feed(protocol);
            }
            EVP_DigestFinal_ex(ctx, digest, &digest_length);
            EVP_MD_CTX_free(ctx);
            static const char hex[] = "0123456789abcdef";
            std::string out;
            out.resize(digest_length * 2);
            for (unsigned int i = 0; i < digest_length; ++i)
            {
                out[i * 2] = hex[(digest[i] >> 4) & 0x0F];
                out[i * 2 + 1] = hex[digest[i] & 0x0F];
            }
            return out;
        }
    } // namespace

    ClientTlsSession::~ClientTlsSession()
    {
        if (session_ != nullptr)
        {
            SSL_SESSION_free(session_);
        }
    }

    void ClientTlsSession::store(SSL_SESSION* value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_ == value)
        {
            return;
        }
        if (session_ != nullptr)
        {
            SSL_SESSION_free(session_);
        }
        session_ = value;
    }

    SSL_SESSION* ClientTlsSession::take()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        SSL_SESSION* value = session_;
        session_ = nullptr;
        if (value != nullptr)
        {
            bool usable = SSL_SESSION_is_resumable(value) != 0;
            const long timeout = SSL_SESSION_get_timeout(value);
            if (timeout > 0 && static_cast<long>(SSL_SESSION_get_time(value)) + timeout <= static_cast<long>(std::time(nullptr)))
            {
                usable = false;
            }
            if (!usable)
            {
                SSL_SESSION_free(value);
                return nullptr;
            }
        }
        return value;
    }

    void attach_client_tls_session(SSL* ssl, const std::shared_ptr<ClientTlsSession>& slot)
    {
        if (ssl == nullptr || !slot)
        {
            return;
        }
        SSL_set_ex_data(ssl, tls_session_ex_index(), slot.get());
        SSL_SESSION* session = slot->take();
        if (session != nullptr)
        {
            if (SSL_set_session(ssl, session) != 1)
            {
                ERR_clear_error();
            }
            SSL_SESSION_free(session);
        }
    }

    void capture_client_tls_session(SSL* ssl, const std::shared_ptr<ClientTlsSession>& slot)
    {
        if (ssl == nullptr || !slot)
        {
            return;
        }
        SSL_SESSION* session = SSL_get1_session(ssl);
        if (session == nullptr)
        {
            return;
        }
        if (SSL_SESSION_is_resumable(session))
        {
            slot->store(session);
        }
        else
        {
            SSL_SESSION_free(session);
        }
    }

    std::shared_ptr<asio::ssl::context> ClientTlsContextCache::get(
        bool verify_tls, const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem, std::string& error_code,
        const std::vector<std::string>& alpn_protocols)
    {
        if (!verify_tls)
        {
            return make_client_tls_context(verify_tls, ca_pem, cert_pem, key_pem, error_code, alpn_protocols);
        }
        std::size_t input_bytes = ca_pem.size() + cert_pem.size() + key_pem.size();
        for (const auto& protocol : alpn_protocols)
        {
            input_bytes += protocol.size();
        }
        constexpr std::size_t kMaxEntryBytes = 512 * 1024;
        constexpr std::size_t kMaxTotalBytes = 4 * 1024 * 1024;
        constexpr std::size_t kMaxEntries = 32;
        if (input_bytes > kMaxEntryBytes)
        {
            return make_client_tls_context(verify_tls, ca_pem, cert_pem, key_pem, error_code, alpn_protocols);
        }
        const std::string key = client_tls_cache_key(verify_tls, ca_pem, cert_pem, key_pem, alpn_protocols);
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = entries_.begin(); it != entries_.end();)
            {
                if (it->expires <= now)
                {
                    total_bytes_ -= it->bytes;
                    it = entries_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            for (std::size_t i = 0; i < entries_.size(); ++i)
            {
                if (entries_[i].key == key)
                {
                    Entry found = std::move(entries_[i]);
                    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
                    entries_.insert(entries_.begin(), std::move(found));
                    return entries_.front().context;
                }
            }
        }
        std::string build_error;
        auto context = make_client_tls_context(verify_tls, ca_pem, cert_pem, key_pem, build_error, alpn_protocols);
        if (!context)
        {
            error_code = build_error;
            return nullptr;
        }
        const std::size_t cost = input_bytes + 256;
        const auto expires = std::chrono::steady_clock::now() + std::chrono::minutes(5);
        std::lock_guard<std::mutex> lock(mutex_);
        for (std::size_t i = 0; i < entries_.size(); ++i)
        {
            if (entries_[i].key == key)
            {
                return entries_[i].context;
            }
        }
        while (!entries_.empty() && (entries_.size() >= kMaxEntries || total_bytes_ + cost > kMaxTotalBytes))
        {
            total_bytes_ -= entries_.back().bytes;
            entries_.pop_back();
        }
        Entry entry;
        entry.key = key;
        entry.context = context;
        entry.bytes = cost;
        entry.expires = expires;
        entries_.insert(entries_.begin(), std::move(entry));
        total_bytes_ += cost;
        return context;
    }

    void ClientTlsContextCache::clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
        total_bytes_ = 0;
    }
#endif

    SocketStream::SocketStream(
        asio::ip::tcp::socket socket,
#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> tls_context,
#endif
        bool is_client, bool verify_tls, std::string server_name
#if SELENITE_ENABLE_TLS
        ,
        std::shared_ptr<ClientTlsSession> tls_session
#endif
        )
        : socket_(std::move(socket))
        , is_client_(is_client)
        , verify_tls_(verify_tls)
        , server_name_(std::move(server_name))
#if SELENITE_ENABLE_TLS
        , tls_context_(std::move(tls_context))
        , tls_session_(std::move(tls_session))
#endif
    {
#if SELENITE_ENABLE_TLS
        if (tls_context_)
        {
            tls_stream_ = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(std::move(socket_), *tls_context_);
            SSL_clear_mode(tls_stream_->native_handle(), SSL_MODE_RELEASE_BUFFERS);
            if (is_client_)
            {
                if (!server_name_.empty())
                {
                    SSL_set_tlsext_host_name(tls_stream_->native_handle(), server_name_.c_str());
                }
                if (verify_tls_)
                {
                    tls_stream_->set_verify_mode(asio::ssl::verify_peer);
                    if (!server_name_.empty())
                    {
                        tls_stream_->set_verify_callback(asio::ssl::host_name_verification(server_name_));
                    }
                }
                else
                {
                    tls_stream_->set_verify_mode(asio::ssl::verify_none);
                }
                if (tls_session_)
                {
                    attach_client_tls_session(tls_stream_->native_handle(), tls_session_);
                }
            }
        }
#endif
    }

    SocketStream::~SocketStream()
    {
        close();
    }

    asio::io_context& SocketStream::io()
    {
        return static_cast<asio::io_context&>(lowest_layer().get_executor().context());
    }

    bool SocketStream::using_tls() const
    {
#if SELENITE_ENABLE_TLS
        return tls_stream_ != nullptr;
#else
        return false;
#endif
    }

    const std::string& SocketStream::alpn_protocol() const
    {
        return alpn_protocol_;
    }

    bool SocketStream::is_open() const
    {
        asio::error_code ec;
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            return tls_stream_->next_layer().is_open();
        }
#endif
        return socket_.is_open();
    }

    asio::ip::tcp::socket& SocketStream::lowest_layer()
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            return tls_stream_->next_layer();
        }
#endif
        return socket_;
    }

    void SocketStream::ensure_peer_cached() const
    {
        if (peer_cached_)
        {
            return;
        }
        asio::error_code ec;
        const asio::ip::tcp::socket& layer = [&]() -> const asio::ip::tcp::socket& {
#if SELENITE_ENABLE_TLS
            if (tls_stream_)
            {
                return tls_stream_->next_layer();
            }
#endif
            return socket_;
        }();
        auto endpoint = layer.remote_endpoint(ec);
        if (ec)
        {
            return;
        }
        peer_address_ = endpoint.address().to_string();
        peer_port_ = endpoint.port();
        peer_cached_ = true;
    }

    std::string SocketStream::peer_address() const
    {
        ensure_peer_cached();
        return peer_address_;
    }

    uint16_t SocketStream::peer_port() const
    {
        ensure_peer_cached();
        return peer_port_;
    }

    void SocketStream::async_handshake(std::function<void(const asio::error_code&)> handler)
    {
        alpn_protocol_.clear();
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            auto self = shared_from_this();
            tls_stream_->async_handshake(
                is_client_ ? asio::ssl::stream_base::client : asio::ssl::stream_base::server,
                [self, handler = std::move(handler)](const asio::error_code& error) mutable {
                    if (!error && self->tls_stream_)
                    {
                        const unsigned char* selected = nullptr;
                        unsigned int selected_len = 0;
                        SSL_get0_alpn_selected(self->tls_stream_->native_handle(), &selected, &selected_len);
                        if (selected && selected_len > 0)
                        {
                            self->alpn_protocol_.assign(reinterpret_cast<const char*>(selected), selected_len);
                        }
                        if (self->is_client_ && self->tls_session_)
                        {
                            capture_client_tls_session(self->tls_stream_->native_handle(), self->tls_session_);
                        }
                    }
                    handler(error);
                });
            return;
        }
#endif
        asio::post(io(), [handler = std::move(handler)]() mutable { handler(asio::error_code()); });
    }

    void SocketStream::async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            tls_stream_->async_read_some(buffer, std::move(handler));
            return;
        }
#endif
        socket_.async_read_some(buffer, std::move(handler));
    }

    void SocketStream::async_write(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            asio::async_write(*tls_stream_, buffer, std::move(handler));
            return;
        }
#endif
        asio::async_write(socket_, buffer, std::move(handler));
    }

    void SocketStream::async_write(
        const std::array<asio::const_buffer, 2>& buffers, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            asio::async_write(*tls_stream_, buffers, std::move(handler));
            return;
        }
#endif
        asio::async_write(socket_, buffers, std::move(handler));
    }

    void SocketStream::close()
    {
        asio::error_code ec;
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            auto& layer = tls_stream_->next_layer();
            if (layer.is_open())
            {
                layer.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
                layer.close(ec);
            }
            return;
        }
#endif
        if (socket_.is_open())
        {
            socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
            socket_.close(ec);
        }
    }
} // namespace selenite
