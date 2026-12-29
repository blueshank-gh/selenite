#pragma once

#include "dyn_sol/dyn_sol.hpp"
#include "selenite_event.hpp"
#include "selenite_inline_callback.hpp"
#include "selenite_transport_buffer.hpp"
#include "selenite_io_pool.hpp"

#include <asio.hpp>

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace selenite
{
    constexpr std::size_t k_default_queue_capacity = 4096;
    constexpr std::size_t k_max_queue_capacity = 1u << 20;
    constexpr std::size_t k_buffer_size = 65536;
    constexpr std::size_t k_default_max_events = 512;
    constexpr std::size_t k_default_max_tasks = 128;
    constexpr std::size_t k_default_max_callback_errors = 256;
    constexpr std::size_t k_limit_max_callback_errors = 65536;
    constexpr std::size_t k_default_max_callback_error_bytes = 1024 * 1024;
    constexpr std::size_t k_limit_max_callback_error_bytes = 64 * 1024 * 1024;

    enum class handle_kind
    {
        tcp_socket,
        tcp_listener,
        udp_socket,
        unix_socket,
        unix_listener
    };

    enum class queue_overflow_mode
    {
        drop,
        error
    };

    struct RuntimeStats
    {
        std::size_t queued = 0;
        std::size_t completions = 0;
        std::size_t capacity = k_default_queue_capacity;
        std::size_t dropped = 0;
        queue_overflow_mode overflow = queue_overflow_mode::drop;
        bool last_error_queue_full = false;
        std::size_t max_events = k_default_max_events;
        std::size_t max_tasks = k_default_max_tasks;
        std::size_t errors_pending = 0;
        std::size_t errors_dropped = 0;
        std::size_t errors_total = 0;
        std::size_t io_workers = 1;
        std::size_t cpu_budget = 1;
        std::size_t cpu_workers = 0;
        std::size_t cpu_workers_requested = 0;
        bool cpu_force = false;
        std::size_t cpu_pool_submissions = 0;
        std::size_t cpu_inline_fallbacks = 0;
        std::size_t cpu_queue_waits = 0;
        std::size_t cpu_cancellations = 0;
        std::size_t cpu_rejected_jobs = 0;
    };

    struct CallbackError
    {
        std::string source;
        std::string message;
    };

    using RuntimeCallback = InlineCallback<void(lua_State*)>;

    struct Runtime;
    class HttpClient;
#if SELENITE_ENABLE_TLS
    class ClientTlsContextCache;
#endif

    // Non-socket asynchronous handles (HTTP client/server, WebSocket) share the
    // owner-thread registry and lifecycle plumbing with Handle without carrying
    // the Asio transport members. Derived types own their workers and their
    // Lua registry references.
    struct AuxHandle
    {
        std::uint64_t id = 0;
        std::uint64_t generation = 0;
        std::weak_ptr<Runtime> runtime;
        std::shared_ptr<Runtime> runtime_keepalive;
        std::atomic<bool> closed{ false };
        bool gc_cleanup = true;
        int self_ref = LUA_NOREF;

        virtual ~AuxHandle() = default;

        // Called on the owner thread. Stops workers and joins them where the
        // backend exposes a dedicated thread.
        virtual void stop_transport() = 0;

        // Called on the owner thread while the state is still alive.
        virtual void release_refs(lua_State* L) = 0;

        virtual bool dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>&, EventPayload&, lua_State*)
        {
            return false;
        }
    };

    constexpr int k_handle_link_connecting = 0;
    constexpr int k_handle_link_connected = 1;
    constexpr int k_handle_link_closed = 2;
    constexpr int k_handle_link_disconnected = 3;

    struct Handle : std::enable_shared_from_this<Handle>
    {
        handle_kind kind = handle_kind::tcp_socket;
        std::uint64_t id = 0;
        std::uint64_t generation = 0;
        std::weak_ptr<Runtime> runtime;
        std::shared_ptr<Runtime> runtime_keepalive;
        std::atomic<bool> closed{ false };
        std::atomic<int> link_status{ k_handle_link_connecting };
        std::atomic<std::uint64_t> attempt_generation{ 0 };
        bool tcp_client = false;
        bool unix_client = false;
        bool connect_tls = false;
        bool connect_verify_tls = true;
        std::string connect_host;
        int connect_port = 0;
        std::string connect_server_name;
        std::string unix_connect_path;
        long connect_timeout_ms = 0;

        // Owner-thread only. Registry references created with luaL_ref.
        int self_ref = LUA_NOREF;
        int on_connect_ref = LUA_NOREF;
        int on_accept_ref = LUA_NOREF;
        int on_data_ref = LUA_NOREF;
        int on_close_ref = LUA_NOREF;
        int on_error_ref = LUA_NOREF;

        RuntimeIoShard* owning_shard = nullptr;
        asio::io_context* owning_io = nullptr;

        // Transport state, touched only on the owning shard.
        asio::ip::tcp::socket tcp_socket;
        asio::ip::tcp::acceptor acceptor;
        asio::ip::udp::socket udp_socket;
        asio::local::stream_protocol::socket unix_socket;
        asio::local::stream_protocol::acceptor unix_acceptor;
        bool unix_bound = false;
        std::string unix_bound_path;
#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> tls_context;
        std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_stream;
#endif
        bool using_tls = false;
        bool nodelay = false;
        bool keepalive = false;
        int recv_buffer = 0;
        int send_buffer = 0;
        long read_timeout_ms = 0;
        long write_timeout_ms = 0;
        std::atomic<bool> read_timed_out{ false };
        std::atomic<bool> write_timed_out{ false };
        asio::steady_timer read_timer;
        asio::steady_timer write_timer;
        std::array<char, k_buffer_size> read_buffer{};
        asio::ip::udp::endpoint udp_last_peer;
        std::mutex listener_connections_mutex;
        std::vector<std::weak_ptr<Handle>> listener_connections;
        OutboundBuffer outbound;

        Handle(asio::io_context& io, handle_kind k);
        Handle(RuntimeIoShard& shard, handle_kind k);

        asio::io_context& transport_io() const;
        bool transport_io_stopped() const;

        template<typename Fn> void post_transport(Fn&& fn)
        {
            asio::post(*owning_io, std::forward<Fn>(fn));
        }

        void close_transport();
        void cancel_io();
        void start_tcp_connect();
        void start_unix_connect();
        void async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
        void async_write(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
        void queue_write(std::string message);
        void do_write();
        void start_read();
        void do_read();
        void start_accept();
        void do_accept();
        void do_unix_accept();
        void start_receive();
        void do_receive();
    };

    inline EventTarget make_event_target(const Handle& handle)
    {
        return EventTarget{ handle.id, handle.generation, EventTargetKind::handle };
    }

    inline EventTarget make_event_target(const AuxHandle& handle)
    {
        return EventTarget{ handle.id, handle.generation, EventTargetKind::aux_handle };
    }

    inline EventTarget make_event_target(const EventTargetBase& target)
    {
        return EventTarget{ target.id, target.generation, EventTargetKind::lifetime };
    }

    struct DrainStorage
    {
        std::vector<RuntimeCallback> completion_callbacks;
        std::vector<StabilizedEvent> completion_events;
        std::vector<RuntimeCallback> callbacks;
        std::vector<StabilizedEvent> events;
    };

    template<typename T, std::size_t BlockSize> class ChunkedQueue
    {
    public:
        bool empty() const
        {
            return size_ == 0;
        }

        std::size_t size() const
        {
            return size_;
        }

        void push_back(T&& value)
        {
            if (blocks_.empty() || blocks_.back()->tail == BlockSize)
            {
                if (spare_)
                {
                    blocks_.push_back(std::move(spare_));
                }
                else
                {
                    blocks_.push_back(std::make_unique<Block>());
                }
            }
            Block& block = *blocks_.back();
            block.slots[block.tail].emplace(std::move(value));
            ++block.tail;
            ++size_;
        }

        T& front()
        {
            Block& block = *blocks_.front();
            return *block.slots[block.head];
        }

        void pop_front()
        {
            Block& block = *blocks_.front();
            block.slots[block.head].reset();
            ++block.head;
            --size_;
            if (block.head == block.tail)
            {
                if (!spare_)
                {
                    auto spare = std::move(blocks_.front());
                    blocks_.pop_front();
                    spare->head = 0;
                    spare->tail = 0;
                    spare_ = std::move(spare);
                }
                else
                {
                    blocks_.pop_front();
                }
            }
        }

        void clear()
        {
            for (auto& block : blocks_)
            {
                for (std::size_t i = block->head; i < block->tail; ++i)
                {
                    block->slots[i].reset();
                }
            }
            blocks_.clear();
            spare_.reset();
            size_ = 0;
        }

    private:
        struct Block
        {
            std::array<std::optional<T>, BlockSize> slots;
            std::size_t head = 0;
            std::size_t tail = 0;
        };

        std::deque<std::unique_ptr<Block>> blocks_;
        std::unique_ptr<Block> spare_;
        std::size_t size_ = 0;
    };

    struct TaskState : std::enable_shared_from_this<TaskState>
    {
        std::uint64_t id = 0;
        std::weak_ptr<Runtime> runtime;
        lua_State* co = nullptr;
        int coroutine_ref = LUA_NOREF;
        bool alive = true;
        bool cancelled = false;
        bool awaiting = false;
        bool queued = false;
        bool first_resume = true;
        int resume_nargs = 0;
        std::function<void(lua_State*, lua_State*)> on_complete;
        std::function<void(lua_State*, const std::string&, const std::string&)> on_error;
    };

    struct ImmediateTaskStart
    {
        lua_State* co = nullptr;
        int coroutine_ref = LUA_NOREF;
        int restored_top = 0;
        int status = 0;
    };

    struct Runtime : std::enable_shared_from_this<Runtime>
    {
        using work_guard_type = asio::executor_work_guard<asio::io_context::executor_type>;

        Runtime();

        lua_State* owner = nullptr;
        std::thread::id owner_thread_id;

        std::mutex queue_mutex;
        ChunkedQueue<RuntimeCallback, 64> queue;
        ChunkedQueue<RuntimeCallback, 64> completion_queue;
        ChunkedQueue<StabilizedEvent, 32> event_queue;
        ChunkedQueue<StabilizedEvent, 32> completion_event_queue;
        DrainStorage drain_storage;
        bool draining = false;
        std::atomic<std::size_t> queue_capacity{ k_default_queue_capacity };
        std::size_t queued_size = 0;
        std::size_t completion_size = 0;
        std::atomic<std::size_t> pump_max_events_{ k_default_max_events };
        std::atomic<std::size_t> pump_max_tasks_{ k_default_max_tasks };
        std::atomic<queue_overflow_mode> overflow_mode{ queue_overflow_mode::drop };
        std::atomic<std::size_t> dropped{ 0 };
        std::atomic<bool> last_error_queue_full{ false };
        std::atomic<bool> closed{ false };

        RuntimeCpuPool cpu_pool;
        RuntimeIoPool io_pool;
        asio::io_context& io;

        std::mutex errors_mutex;
        std::vector<CallbackError> errors;
        std::size_t errors_bytes = 0;
        std::size_t max_callback_errors = k_default_max_callback_errors;
        std::size_t max_callback_error_bytes = k_default_max_callback_error_bytes;
        std::atomic<std::size_t> errors_pending{ 0 };
        std::atomic<std::size_t> errors_dropped{ 0 };
        std::atomic<std::size_t> errors_total{ 0 };
        std::condition_variable queue_cv;
        std::atomic<std::size_t> queue_waiters{ 0 };
        int on_error_ref = LUA_NOREF;

        std::mutex handles_mutex;
        std::unordered_map<std::uint64_t, std::shared_ptr<Handle>> handles;
        std::atomic<std::size_t> handle_count_value{ 0 };
        std::atomic<std::uint64_t> next_id{ 1 };
        std::atomic<std::uint64_t> next_generation{ 1 };

        std::mutex aux_mutex;
        std::unordered_map<std::uint64_t, std::shared_ptr<AuxHandle>> aux_handles;
        std::atomic<std::size_t> aux_handle_count_value{ 0 };

        std::mutex event_targets_mutex;
        std::unordered_map<std::uint64_t, std::shared_ptr<EventTargetBase>> event_targets;

        struct EndpointEntry
        {
            std::uint64_t id = 0;
            int userdata_ref = LUA_NOREF;
            std::weak_ptr<AuxHandle> aux;
            std::weak_ptr<Handle> handle;
        };

        std::mutex endpoints_mutex;
        std::unordered_map<std::string, EndpointEntry> endpoints;

        std::shared_ptr<HttpClient> http_client;
#if SELENITE_ENABLE_TLS
        std::shared_ptr<ClientTlsContextCache> tls_context_cache;
#endif

        std::unordered_map<std::uint64_t, std::shared_ptr<TaskState>> tasks;
        std::deque<std::shared_ptr<TaskState>> ready_tasks;
        std::vector<int> immediate_coroutine_pool;
        std::uint64_t next_task_id = 1;

        std::mutex gc_cleanup_mutex;
        std::vector<std::function<void(lua_State*)>> gc_cleanups;
        std::atomic<bool> gc_cleanups_pending{ false };

        std::shared_ptr<TaskState> start_task(
            lua_State* L, int nargs, std::function<void(lua_State*, lua_State*)> on_complete,
            std::function<void(lua_State*, const std::string&, const std::string&)> on_error);
        std::shared_ptr<TaskState> start_task_immediate(
            lua_State* L, int nargs, std::function<void(lua_State*, lua_State*)> on_complete,
            std::function<void(lua_State*, const std::string&, const std::string&)> on_error);
        ImmediateTaskStart begin_immediate_task(lua_State* L, int nargs);
        void extract_immediate_task_error(lua_State* co, std::string& message, std::string& traceback) const;
        void finish_immediate_task(lua_State* L, ImmediateTaskStart& start);
        void discard_immediate_task(lua_State* L, ImmediateTaskStart& start);
        std::shared_ptr<TaskState> adopt_immediate_task(
            lua_State* L, ImmediateTaskStart& start, std::function<void(lua_State*, lua_State*)> on_complete,
            std::function<void(lua_State*, const std::string&, const std::string&)> on_error);
        template<typename OnComplete, typename OnError>
        std::shared_ptr<TaskState> start_task_immediate_noalloc(lua_State* L, int nargs, OnComplete&& on_complete, OnError&& on_error);
        void mark_task_ready(const std::shared_ptr<TaskState>& task);
        void handle_task_resume(lua_State* L, const std::shared_ptr<TaskState>& task, int status);
        void resume_ready_tasks(lua_State* L, std::size_t max_resumes);
        void cancel_task(lua_State* L, const std::shared_ptr<TaskState>& task);
        void cancel_all_tasks(lua_State* L);
        std::size_t task_count();

        void start();
        void shutdown(lua_State* L);
        void defer_gc_cleanup(std::function<void(lua_State*)> fn);
        void drain_gc_cleanups(lua_State* L);
        void abandon_gc_cleanups();
        bool post(RuntimeCallback fn);
        bool post_completion(RuntimeCallback fn);
        bool post(StabilizedEvent event);
        bool post_completion(StabilizedEvent event);
        bool post_event(StabilizedEvent event);
        bool post_completion_event(StabilizedEvent event);
        std::size_t drain(std::size_t max_events);
        void add_handle(const std::shared_ptr<Handle>& h);
        void remove_handle(std::uint64_t id, lua_State* L = nullptr);
        void add_aux_handle(const std::shared_ptr<AuxHandle>& h);
        void remove_aux_handle(std::uint64_t id, lua_State* L = nullptr);
        bool push_existing_aux_endpoint(lua_State* L, const std::string& key, std::shared_ptr<AuxHandle>* existing_out = nullptr);
        bool push_existing_handle_endpoint(lua_State* L, const std::string& key);
        void register_aux_endpoint(const std::string& key, const std::shared_ptr<AuxHandle>& h, int userdata_ref);
        void register_handle_endpoint(const std::string& key, const std::shared_ptr<Handle>& h, int userdata_ref);
        void unregister_endpoint(const std::string& key, std::uint64_t id, lua_State* L = nullptr);
        void release_endpoint_async(const std::string& key, std::uint64_t id);
        bool add_event_target(const std::shared_ptr<EventTargetBase>& target);
        void remove_event_target(std::uint64_t id);
        void retire_event_target(const std::shared_ptr<EventTargetBase>& target);
        std::size_t handle_count();
        std::size_t aux_handle_count();
        std::size_t queued_count();
        void configure(std::size_t capacity, queue_overflow_mode mode);
        void configure_pump(std::size_t max_events, std::size_t max_tasks);
        void configure_errors(std::size_t max_entries, std::size_t max_bytes);
        std::size_t pump_max_events() const;
        std::size_t pump_max_tasks() const;
        void notify_queue_waiter(bool all = false);
        std::size_t error_max_entries();
        std::size_t error_max_bytes();
        bool wait_for_work(bool has_timeout, std::chrono::steady_clock::time_point deadline, bool include_errors = true);
        bool configure_io_threads(std::size_t count, std::string* error = nullptr);
        bool configure_io_threads_auto(std::string* error = nullptr);
        bool configure_io_threads(const std::string& value, std::string* error = nullptr);
        bool configure_cpu_threads(std::size_t count, std::string* error = nullptr);
        bool configure_cpu_threads(std::size_t count, bool force, std::string* error = nullptr);
        bool configure_cpu_threads_auto(std::string* error = nullptr);
        bool configure_cpu_threads(const std::string& value, std::string* error = nullptr);
        bool configure_cpu_force(bool force, std::string* error = nullptr);
        bool can_reconfigure_io();
        std::size_t io_worker_count();
        std::size_t cpu_worker_count();
        std::size_t cpu_budget();
        std::uint64_t worker_cpu_time_ns();
        void assert_owner_thread() const;
        std::size_t capacity();
        queue_overflow_mode overflow_mode_value();
        RuntimeStats stats();
        bool push_error(CallbackError error);
        std::vector<CallbackError> take_errors();
        void requeue_errors(std::vector<CallbackError>& batch, std::size_t start);
    };

    std::string make_endpoint_key(const char* kind, const std::string& host, uint16_t port);

    std::shared_ptr<Runtime> ensure_runtime(lua_State* L);
    std::shared_ptr<Runtime> get_runtime(lua_State* L);
    void destroy_runtime(lua_State* L);

    inline bool lua_is_removal_sentinel(lua_State* L, int index)
    {
        const int type = lua_type(L, index);
        return type == LUA_TNIL || (type == LUA_TBOOLEAN && lua_toboolean(L, index) == 0);
    }

    inline int lua_capture_optional_handler(lua_State* L, int index)
    {
        if (lua_is_removal_sentinel(L, index))
        {
            return LUA_NOREF;
        }
        luaL_checktype(L, index, LUA_TFUNCTION);
        lua_pushvalue(L, index);
        return luaL_ref(L, LUA_REGISTRYINDEX);
    }

    void unref_ref(lua_State* L, int& ref);
    int register_self_reference(lua_State* L, int index, bool weak);
    bool push_self_reference(lua_State* L, int ref);
    void unref_self_reference(lua_State* L, int& ref);
    void unref_all(lua_State* L, Handle& h);
    void push_error_table(lua_State* L, const char* code, const std::string& message);
    std::string lua_error_message(lua_State* L, int index);
    bool pcall_callback(lua_State* L, int nargs, int nresults, const char* source);
    void report_callback_error(lua_State* L, const char* source, const char* message);
    void report_callback_error(lua_State* L, const char* source, const std::string& message);
    void report_callback_error(lua_State* L, const char* source);

    template<typename OnComplete, typename OnError>
    std::shared_ptr<TaskState> Runtime::start_task_immediate_noalloc(lua_State* L, int nargs, OnComplete&& on_complete, OnError&& on_error)
    {
        ImmediateTaskStart start = begin_immediate_task(L, nargs);
        if (start.status == 0)
        {
            if (!closed.load())
            {
                int top = lua_gettop(L);
                try
                {
                    on_complete(L, start.co);
                }
                catch (...)
                {
                    lua_settop(L, top);
                    report_callback_error(L, "task", "task completion error");
                }
                lua_settop(L, top);
            }
            lua_settop(L, start.restored_top);
            finish_immediate_task(L, start);
            return nullptr;
        }
        if (start.status != LUA_YIELD)
        {
            std::string message;
            std::string traceback;
            extract_immediate_task_error(start.co, message, traceback);
            if (!closed.load())
            {
                int top = lua_gettop(L);
                try
                {
                    on_error(L, message, traceback);
                }
                catch (...)
                {
                }
                lua_settop(L, top);
            }
            lua_settop(L, start.restored_top);
            discard_immediate_task(L, start);
            return nullptr;
        }
        lua_settop(L, start.restored_top);
        std::function<void(lua_State*, lua_State*)> complete_cb(std::forward<OnComplete>(on_complete));
        std::function<void(lua_State*, const std::string&, const std::string&)> error_cb(std::forward<OnError>(on_error));
        return adopt_immediate_task(L, start, std::move(complete_cb), std::move(error_cb));
    }

    template<typename PushArgs> inline void invoke_self(lua_State* L, const std::shared_ptr<Handle>& h, int ref, PushArgs&& push_args)
    {
        if (h->closed.load() || ref == LUA_NOREF || ref == LUA_REFNIL || h->self_ref == LUA_NOREF)
        {
            return;
        }

        int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
        if (!push_self_reference(L, h->self_ref))
        {
            lua_settop(L, top);
            return;
        }
        int nargs = 1;
        if constexpr (!std::is_same_v<std::decay_t<PushArgs>, std::nullptr_t>)
        {
            nargs += push_args(L);
        }
        pcall_callback(L, nargs, 0, "callback");
        lua_settop(L, top);
    }

    void raw_setup_metatable(lua_State* L);
    void push_handle_userdata(lua_State* L, const std::shared_ptr<Handle>& h, bool weak = true);
    std::shared_ptr<Handle> check_handle(lua_State* L, int index);

    int module_open(lua_State* L);
    int module_close(lua_State* L);

    int selenite_runtime(lua_State* L);
    int selenite_runtime_call(lua_State* L);
    int selenite_runtime_poll(lua_State* L);
    int selenite_runtime_errors(lua_State* L);
    int selenite_runtime_configure(lua_State* L);
    int selenite_runtime_stats(lua_State* L);
    int selenite_runtime_wait(lua_State* L);
    int selenite_runtime_on_error(lua_State* L);
    int util_now(lua_State* L);
    int util_sleep(lua_State* L);
    int util_await(lua_State* L);
    int util_promise(lua_State* L);

    void task_cancel(lua_State* L, const std::shared_ptr<TaskState>& task);
    void task_mark_ready(const std::shared_ptr<TaskState>& task);

    int raw_tcp_connect(lua_State* L);
    int raw_tcp_listen(lua_State* L);
    int raw_udp_bind(lua_State* L);
    int raw_unix_connect(lua_State* L);
    int raw_unix_listen(lua_State* L);
} // namespace selenite
