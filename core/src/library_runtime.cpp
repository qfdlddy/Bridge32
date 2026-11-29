#include "zb/library_runtime.h"

#include <sys/syscall.h>
#include <unistd.h>

#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

#include "zb/log.h"
#include "zb/platform_compat_hostcalls.h"
#include "zb/runtime_report.h"

namespace zb {

namespace {

constexpr std::chrono::milliseconds kCarrierParkTimeout{10000};

struct Response {
    bool ok = false;
    std::optional<GuestResult> result;
    std::string error;
};

struct Command {
    enum class Kind { Load, Symbol, Call, SpawnCarrier };
    Kind kind = Kind::Call;
    std::uint32_t value = 0;
    std::uint32_t flags = 0;
    std::string text;
    GuestCall args;
    std::promise<Response> done;
};

using Invoke = std::function<std::optional<GuestResult>(std::uint32_t function, const GuestCall& args)>;

std::string exit_message(int status) {
    if (status == ZB_HOST_EXIT_PRELOAD) return "zbhost could not preload a library (status 4)";
    return "zbhost exited with status " + std::to_string(status);
}

// A carrier guest pthread inside its PARK host call. Guarded by Impl::mutex. Only a carrier
// that is inside PARK is listed as available, so a lease never starts while the carrier runs
// guest code; a leased carrier does not leave PARK until it is released.
struct ParkedCarrier {
    enum class State { Available, Leased, Released };
    GuestThread* thread = nullptr;
    State state = State::Available;
    bool listed = false;
};

}  // namespace

struct LibraryRuntime::Impl {
    Process process;
    Process::HostCallHandler chained;
    Process::FastHostCallHandler fast_chained = nullptr;
    void* fast_chained_ctx = nullptr;
    std::thread runner;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable carrier_cv;
    std::deque<std::shared_ptr<Command>> commands;
    std::deque<std::shared_ptr<ParkedCarrier>> available;
    std::unordered_map<GuestThread*, std::shared_ptr<ParkedCarrier>> carriers;
    zb_service_api api{};
    GuestThread* service = nullptr;
    std::thread::id service_id;
    std::atomic<std::uint32_t> gl_epoch{1};
    std::atomic<std::uint32_t> guest_gl_epoch_addr{0};
    std::atomic<std::uint32_t> gl_delete_epoch{1};
    std::atomic<std::uint32_t> guest_gl_delete_epoch_addr{0};
    std::atomic<bool> guest_gl_epochs_split{false};
    bool started = false;
    bool ready = false;
    bool finished = false;
    std::string startup_error;

    bool validate_api(std::uint32_t address, std::string& error) {
        const std::uint8_t* source = process.memory().host_ptr(address, sizeof api, kPageRead);
        if (source == nullptr) {
            error = "zbhost passed an unreadable service API";
            return false;
        }
        zb_service_api candidate;
        std::memcpy(&candidate, source, sizeof candidate);
        if (candidate.size != sizeof candidate || candidate.version != ZB_SERVICE_PROTOCOL_VERSION) {
            error = "zbhost service protocol mismatch";
            return false;
        }
        if (candidate.dlopen_fn == 0 || candidate.dlsym_fn == 0 || candidate.dlerror_fn == 0 ||
            candidate.spawn_carrier_fn == 0 || candidate.malloc_fn == 0 || candidate.free_fn == 0 ||
            candidate.scratch_size == 0 || candidate.scratch_size > ZB_SERVICE_SCRATCH_SIZE ||
            process.memory().host_ptr(candidate.scratch, candidate.scratch_size, kPageWrite) == nullptr) {
            error = "zbhost passed an invalid service API";
            return false;
        }
        api = candidate;
        return true;
    }

    bool copy_text(std::uint32_t buffer, std::uint32_t size, const std::string& text, std::string& error) {
        if (text.find('\0') != std::string::npos || text.size() + 1 > size) {
            error = "guest loader string does not fit its scratch buffer";
            return false;
        }
        std::uint8_t* destination = process.memory().host_ptr(buffer, text.size() + 1, kPageWrite);
        if (destination == nullptr) {
            error = "guest loader scratch buffer is not writable";
            return false;
        }
        std::memcpy(destination, text.c_str(), text.size() + 1);
        return true;
    }

    std::string read_text(std::uint32_t address) {
        if (address == 0) return "guest dlerror returned null";
        std::string text;
        for (std::uint32_t i = 0; i < ZB_SERVICE_SCRATCH_SIZE; ++i) {
            if (static_cast<std::uint64_t>(address) + i >= kGuestSpaceSize) {
                return "guest dlerror returned an unreadable string";
            }
            const std::uint8_t* byte = process.memory().host_ptr(address + i, 1, kPageRead);
            if (byte == nullptr) return "guest dlerror returned an unreadable string";
            if (*byte == 0) return text;
            text.push_back(static_cast<char>(*byte));
        }
        return "guest dlerror string is not terminated";
    }

    // dlerror is per guest thread: read it through the same invoke as the failed call.
    std::string last_dlerror(const Invoke& invoke) {
        const auto result = invoke(api.dlerror_fn, GuestCall{});
        return result ? read_text(result->r0) : "guest dlerror call failed";
    }

    std::uint32_t load(const Invoke& invoke, std::uint32_t buffer, std::uint32_t size, const std::string& path,
                       std::uint32_t guest_flags, std::string& error) {
        if (!copy_text(buffer, size, path, error)) return 0;
        GuestCall args;
        args.regs = {buffer, guest_flags, 0, 0};
        const auto result = invoke(api.dlopen_fn, args);
        if (!result) {
            error = "guest dlopen call failed";
            return 0;
        }
        if (result->r0 == 0) error = last_dlerror(invoke);
        return result->r0;
    }

    std::uint32_t symbol(const Invoke& invoke, std::uint32_t buffer, std::uint32_t size, std::uint32_t handle,
                         const std::string& name, std::string& error) {
        if (!copy_text(buffer, size, name, error)) return 0;
        GuestCall args;
        args.regs = {handle, buffer, 0, 0};
        const auto result = invoke(api.dlsym_fn, args);
        if (!result) {
            error = "guest dlsym call failed";
            return 0;
        }
        if (result->r0 == 0) error = last_dlerror(invoke);
        return result->r0;
    }

    Response execute(GuestThread& thread, const Command& command) {
        const Invoke invoke = [&](std::uint32_t function, const GuestCall& args) {
            return process.call_guest(thread, function, args);
        };
        Response response;
        switch (command.kind) {
        case Command::Kind::Load:
            response.result = GuestResult{
                load(invoke, api.scratch, api.scratch_size, command.text, command.flags, response.error), 0};
            response.ok = response.result->r0 != 0;
            break;
        case Command::Kind::Symbol:
            response.result = GuestResult{
                symbol(invoke, api.scratch, api.scratch_size, command.value, command.text, response.error), 0};
            response.ok = response.result->r0 != 0;
            break;
        case Command::Kind::Call:
            response.result = invoke(command.value, command.args);
            response.ok = response.result.has_value();
            if (!response.ok) response.error = "guest service call failed";
            break;
        case Command::Kind::SpawnCarrier:
            // The carrier JIT only runs bionic thread start-up, parking and exit.
            thread.child_code_cache_size = kCarrierCodeCacheSize;
            response.result = invoke(api.spawn_carrier_fn, GuestCall{});
            thread.child_code_cache_size = 0;
            if (!response.result) {
                response.error = "guest pthread_create call failed";
            } else if (response.result->r0 != 0) {
                response.error = "guest pthread_create returned " + std::to_string(response.result->r0);
            } else {
                response.ok = true;
            }
            break;
        }
        return response;
    }

    // Serves commands until a signal must be delivered (r0 = AGAIN) or the guest is exiting.
    void serve(GuestThread& thread) {
        for (;;) {
            const std::uint32_t token = thread.park_token();
            if (process.exiting()) {
                thread.regs()[0] = 1;
                return;
            }
            if (thread.has_pending_signals(thread.sigmask.load(std::memory_order_acquire))) {
                thread.regs()[0] = ZB_SERVICE_AGAIN;
                return;
            }
            std::shared_ptr<Command> command;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!commands.empty()) {
                    command = commands.front();
                    commands.pop_front();
                }
            }
            if (!command) {
                thread.park(token);
                continue;
            }
            command->done.set_value(execute(thread, *command));
            if (process.exiting()) {
                thread.regs()[0] = 1;
                return;
            }
        }
    }

    bool handle_ready(GuestThread& thread) {
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!ready) {
                std::string error;
                if (!validate_api(thread.regs()[0], error)) {
                    startup_error = std::move(error);
                    lock.unlock();
                    cv.notify_all();
                    thread.regs()[0] = 1;
                    return true;
                }
                service = &thread;
                service_id = std::this_thread::get_id();
                ready = true;
                lock.unlock();
                cv.notify_all();
            }
        }
        serve(thread);
        return true;
    }

    // PARK: publish this carrier, deliver its signals while it is unleased, and return 0 once a
    // borrower has released it.
    bool park_carrier(GuestThread& thread) {
        std::shared_ptr<ParkedCarrier> record;
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::shared_ptr<ParkedCarrier>& slot = carriers[&thread];
            if (!slot) {
                slot = std::make_shared<ParkedCarrier>();
                slot->thread = &thread;
            }
            record = slot;
        }
        // Detach before publishing into `available` so host signals landing on this host thread
        // route to the process signal target instead of racing with borrow() acquiring the lease.
        Process::set_current_thread(nullptr);
        for (;;) {
            const std::uint32_t token = thread.park_token();
            bool published = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (record->state == ParkedCarrier::State::Released) {
                    carriers.erase(&thread);
                    break;
                }
                if (record->state == ParkedCarrier::State::Available) {
                    if (process.exiting() || finished) {
                        if (record->listed) {
                            std::erase(available, record);
                            record->listed = false;
                        }
                        carriers.erase(&thread);
                        break;
                    }
                    if (thread.has_pending_signals(thread.sigmask.load(std::memory_order_acquire))) {
                        if (record->listed) {
                            std::erase(available, record);
                            record->listed = false;
                        }
                        Process::set_current_thread(&thread);
                        thread.regs()[0] = ZB_SERVICE_AGAIN;
                        return true;
                    }
                    if (!record->listed) {
                        available.push_back(record);
                        record->listed = true;
                        published = true;
                    }
                }
            }
            if (published) carrier_cv.notify_all();
            thread.park(token);
        }
        Process::set_current_thread(&thread);
        thread.regs()[0] = 0;
        return true;
    }

    std::mutex gl_epoch_mutex;

    bool register_gl_epoch(GuestThread& thread) {
        const std::uint32_t addr = thread.regs()[0];
        if ((addr & 3u) != 0) {
            thread.regs()[0] = 0xFFFFFFFFu;
            return true;
        }
        std::uint8_t* ptr = process.memory().host_ptr(addr, sizeof(std::uint32_t), kPageWrite);
        if (ptr == nullptr) {
            thread.regs()[0] = 0xFFFFFFFFu;
            return true;
        }
        std::lock_guard<std::mutex> lock(gl_epoch_mutex);
        const std::uint32_t current = gl_epoch.load(std::memory_order_acquire);
        __atomic_store_n(reinterpret_cast<std::uint32_t*>(ptr), current, __ATOMIC_RELEASE);
        guest_gl_epoch_addr.store(addr, std::memory_order_release);

        const std::uint32_t del_addr = thread.regs()[1];
        const std::uint32_t struct_size = thread.regs()[2];
        if (del_addr != 0 && (del_addr & 3u) == 0) {
            std::uint8_t* del_ptr =
                process.memory().host_ptr(del_addr, sizeof(std::uint32_t), kPageRead | kPageWrite);
            if (del_ptr != nullptr) {
                auto* word = reinterpret_cast<std::uint32_t*>(del_ptr);
                const std::uint32_t del_current = gl_delete_epoch.load(std::memory_order_acquire);
                std::uint32_t existing = __atomic_load_n(word, __ATOMIC_ACQUIRE);
                while (existing < del_current) {
                    if (__atomic_compare_exchange_n(word, &existing, del_current, false,
                                                    __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
                        break;
                    }
                }
                guest_gl_delete_epoch_addr.store(del_addr, std::memory_order_release);
            }
        }
        if (struct_size == sizeof(zb_gl_epochs)) {
            std::uint8_t* ep_ptr =
                process.memory().host_ptr(addr, sizeof(zb_gl_epochs), kPageRead | kPageWrite);
            if (ep_ptr != nullptr) {
                auto* ep = reinterpret_cast<zb_gl_epochs*>(ep_ptr);
                const std::uint32_t del_current = gl_delete_epoch.load(std::memory_order_acquire);
                std::uint32_t prog_existing = __atomic_load_n(&ep->prog_delete_epoch, __ATOMIC_ACQUIRE);
                while (prog_existing < del_current) {
                    if (__atomic_compare_exchange_n(&ep->prog_delete_epoch, &prog_existing,
                                                    del_current, false, __ATOMIC_RELEASE,
                                                    __ATOMIC_ACQUIRE)) {
                        break;
                    }
                }
                guest_gl_epochs_split.store(true, std::memory_order_release);
            }
        }
        thread.regs()[0] = 0;
        return true;
    }

    bool register_gl_batch(GuestThread& thread) {
        const std::uint32_t addr = thread.regs()[0];
        const std::uint32_t slot_addr = thread.regs()[1];
        const auto record_slot = [&] {
            if (slot_addr != 0 && (slot_addr & 3u) == 0 &&
                process.memory().host_ptr(slot_addr, 16, kPageRead | kPageWrite) != nullptr) {
                thread.add_gl_slot_addr(slot_addr);
            }
        };
        if ((addr & 3u) != 0) {
            thread.regs()[0] = 0xFFFFFFFFu;
            thread.regs()[1] = 0;
            return true;
        }
        const std::uint32_t existing = thread.gl_batch_addr();
        if (existing != 0 && existing != addr &&
            process.memory().host_ptr(existing, sizeof(zb_gl_batch_header),
                                      kPageRead | kPageWrite) != nullptr) {
            // Keep the single per-thread batch buffer already owned by the other GL stub library
            // (e.g. libGLESv2 + libGLESv1_CM loaded together) so commands stay strictly FIFO,
            // while still recording this second library's TLS slot so both are released on exit.
            record_slot();
            thread.regs()[0] = 0;
            thread.regs()[1] = existing;
            return true;
        }
        const std::uint64_t epoch = process.memory().protection_epoch();
        std::uint8_t* ptr = process.memory().host_ptr(addr, sizeof(zb_gl_batch_header), kPageRead | kPageWrite);
        if (ptr == nullptr) {
            thread.regs()[0] = 0xFFFFFFFFu;
            thread.regs()[1] = 0;
            return true;
        }
        if (existing != addr) {
            auto* hdr = reinterpret_cast<zb_gl_batch_header*>(ptr);
            hdr->count = 0;
            hdr->used_words = 0;
            hdr->pending_active_tex = 0;
        }
        thread.set_gl_batch_addr(addr);
        thread.set_gl_batch_host_ptr(ptr, epoch);
        record_slot();
        thread.regs()[0] = 0;
        thread.regs()[1] = addr;
        return true;
    }

    bool handle_host_call(std::uint32_t index, GuestThread& thread) {
        if (index >= ZB_RUNTIME_HOST_CALL_FIRST && index <= ZB_RUNTIME_HOST_CALL_LAST) {
            if (index == ZB_SERVICE_READY_INDEX) return handle_ready(thread);
            if (index == ZB_CARRIER_PARK_INDEX) return park_carrier(thread);
            if (index == ZB_GL_EPOCH_REGISTER_INDEX) return register_gl_epoch(thread);
            if (index == ZB_GL_BATCH_REGISTER_INDEX) return register_gl_batch(thread);
            if (index == ZB_GL_BATCH_FLUSH_INDEX) {
                return chained && chained(index, thread);
            }
            return false;
        }
        if (index == ZB_COMPAT_HC_UnsupportedEntryPoint) {
            process.flush_gl_batch(thread);
        }
        return chained && chained(index, thread);
    }

    static bool fast_host_call_entry(void* ctx, std::uint32_t index, GuestThread& thread) {
        auto* self = static_cast<Impl*>(ctx);
        if (index >= ZB_RUNTIME_HOST_CALL_FIRST && index <= ZB_RUNTIME_HOST_CALL_LAST) {
            if (index == ZB_GL_BATCH_FLUSH_INDEX && self->fast_chained != nullptr) {
                return self->fast_chained(self->fast_chained_ctx, index, thread);
            }
            return false;
        }
        return self->fast_chained != nullptr &&
               self->fast_chained(self->fast_chained_ctx, index, thread);
    }

    Response submit(std::shared_ptr<Command> command) {
        std::future<Response> future = command->done.get_future();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!ready || finished || service == nullptr) {
                return {false, std::nullopt, "guest library runtime is not running"};
            }
            if (std::this_thread::get_id() == service_id) {
                return {false, std::nullopt, "guest service request made on the service thread; use call_on_current"};
            }
            commands.push_back(std::move(command));
            service->wake();
        }
        return future.get();
    }
};

struct LibraryRuntime::Carrier::State {
    Impl* impl = nullptr;
    std::shared_ptr<ParkedCarrier> parked;
    std::unique_ptr<GuestThread> borrower;
    std::thread::id owner;
    std::uint32_t scratch = 0;
};

LibraryRuntime::LibraryRuntime() : impl_(std::make_unique<Impl>()) {}

LibraryRuntime::~LibraryRuntime() {
    if (!impl_->runner.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->ready || !impl_->finished) {
            log("LibraryRuntime destroyed after start; the runtime is process-lifetime");
            std::abort();
        }
    }
    impl_->runner.join();
}

void LibraryRuntime::set_host_call_handler(Process::HostCallHandler handler) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->started) {
        log("LibraryRuntime::set_host_call_handler called after start");
        std::abort();
    }
    impl_->chained = std::move(handler);
}

void LibraryRuntime::set_fast_host_call_handler(Process::FastHostCallHandler handler, void* ctx) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->started) {
        log("LibraryRuntime::set_fast_host_call_handler called after start");
        std::abort();
    }
    impl_->fast_chained = handler;
    impl_->fast_chained_ctx = ctx;
}

bool LibraryRuntime::start(const LibraryRuntimeOptions& options, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->started) {
            error = "guest library runtime was already started";
            return false;
        }
        impl_->started = true;
    }
    Impl* impl = impl_.get();
    impl->process.set_sysroot(options.sysroot);
    for (const std::string& dir : options.guest_library_dirs) impl->process.add_library_dir(dir);
    impl->process.set_host_call_handler(
        [impl](std::uint32_t index, GuestThread& thread) { return impl->handle_host_call(index, thread); });
    if (impl->fast_chained != nullptr) {
        impl->process.set_fast_host_call_handler(&Impl::fast_host_call_entry, impl);
    }
    impl->process.set_main_teardown_hook([impl] {
        std::deque<std::shared_ptr<Command>> pending;
        const std::string msg = exit_message(impl->process.exit_status());
        {
            std::lock_guard<std::mutex> lock(impl->mutex);
            impl->service = nullptr;
            impl->finished = true;
            if (!impl->ready && impl->startup_error.empty()) impl->startup_error = msg;
            pending.swap(impl->commands);
            // Wake every unleased parked carrier under impl->mutex so wait_for_threads() never hangs.
            for (const auto& [t, rec] : impl->carriers) {
                if (rec && rec->state == ParkedCarrier::State::Available) t->wake();
            }
        }
        impl->cv.notify_all();
        impl->carrier_cv.notify_all();
        for (const auto& command : pending) command->done.set_value({false, std::nullopt, msg});
    });
    std::vector<std::string> guest_env = options.guest_environment;
    const char* const disable_fast_mem = std::getenv("ZB_DISABLE_FAST_MEM");
    if (disable_fast_mem == nullptr || disable_fast_mem[0] != '1') {
        bool has_compat = false;
        for (const std::string& dir : options.guest_library_dirs) {
            if (!dir.empty() && ::access((dir + "/libzbcompat.so").c_str(), R_OK) == 0) {
                has_compat = true;
                break;
            }
        }
        if (!has_compat) {
            for (const std::string& entry : guest_env) {
                if (entry.rfind("LD_LIBRARY_PATH=", 0) != 0) continue;
                std::size_t pos = 16;
                while (pos <= entry.size()) {
                    const std::size_t colon = entry.find(':', pos);
                    const std::string dir =
                        entry.substr(pos, colon == std::string::npos ? std::string::npos : colon - pos);
                    if (!dir.empty() && ::access((dir + "/libzbcompat.so").c_str(), R_OK) == 0) {
                        has_compat = true;
                        break;
                    }
                    if (colon == std::string::npos) break;
                    pos = colon + 1;
                }
                if (has_compat) break;
            }
        }
        if (has_compat) {
            bool updated = false;
            for (std::string& entry : guest_env) {
                if (entry.rfind("LD_PRELOAD=", 0) == 0) {
                    if (entry.find("libzbcompat.so") == std::string::npos) {
                        entry = "LD_PRELOAD=libzbcompat.so:" + entry.substr(11);
                    }
                    updated = true;
                    break;
                }
            }
            if (!updated) guest_env.emplace_back("LD_PRELOAD=libzbcompat.so");
        }
    }
    std::vector<std::string> argv = {options.zbhost, std::to_string(options.target_sdk)};
    if (!options.preload.empty()) argv.push_back(options.preload);
    impl->runner = std::thread([impl, argv, options, guest_env = std::move(guest_env)] {
        const int status = impl->process.run(options.zbhost, argv, guest_env);
        runtime_report().note_guest_exit(exit_message(status));
        std::deque<std::shared_ptr<Command>> pending;
        {
            std::lock_guard<std::mutex> lock(impl->mutex);
            impl->service = nullptr;
            impl->finished = true;
            if (!impl->ready && impl->startup_error.empty()) impl->startup_error = exit_message(status);
            pending.swap(impl->commands);
            for (const auto& [t, rec] : impl->carriers) {
                if (rec && rec->state == ParkedCarrier::State::Available) t->wake();
            }
        }
        impl->cv.notify_all();
        impl->carrier_cv.notify_all();
        for (const auto& command : pending) command->done.set_value({false, std::nullopt, exit_message(status)});
    });

    std::unique_lock<std::mutex> lock(impl->mutex);
    const bool settled = impl->cv.wait_for(lock, options.ready_timeout, [impl] {
        return impl->ready || impl->finished || !impl->startup_error.empty();
    });
    if (impl->ready) return true;
    error = settled ? impl->startup_error
                    : "zbhost did not report ready within " + std::to_string(options.ready_timeout.count()) + " ms";
    if (!impl->finished) {
        impl->process.request_exit(1);
        impl->cv.wait_for(lock, std::chrono::seconds(2), [impl] { return impl->finished; });
    }
    return false;
}

std::uint32_t LibraryRuntime::load_library(const std::string& path, std::uint32_t guest_flags, std::string& error) {
    auto command = std::make_shared<Command>();
    command->kind = Command::Kind::Load;
    command->text = path;
    command->flags = guest_flags;
    Response response = impl_->submit(std::move(command));
    if (!response.ok) {
        error = std::move(response.error);
        return 0;
    }
    return response.result->r0;
}

std::uint32_t LibraryRuntime::find_symbol(std::uint32_t handle, const std::string& name, std::string& error) {
    auto command = std::make_shared<Command>();
    command->kind = Command::Kind::Symbol;
    command->value = handle;
    command->text = name;
    Response response = impl_->submit(std::move(command));
    if (!response.ok) {
        error = std::move(response.error);
        return 0;
    }
    return response.result->r0;
}

std::optional<GuestResult> LibraryRuntime::call_on_service(std::uint32_t function, const GuestCall& args) {
    auto command = std::make_shared<Command>();
    command->kind = Command::Kind::Call;
    command->value = function;
    command->args = args;
    Response response = impl_->submit(std::move(command));
    return response.ok ? response.result : std::nullopt;
}

std::optional<GuestResult> LibraryRuntime::call_on_current(std::uint32_t function, const GuestCall& args) {
    GuestThread* thread = Process::current_thread();
    if (thread == nullptr) return std::nullopt;
    auto result = impl_->process.call_guest(*thread, function, args);
    if (thread->gl_batch_addr() != 0) {
        impl_->process.flush_gl_batch(*thread);
    }
    return result;
}

std::unique_ptr<LibraryRuntime::Carrier> LibraryRuntime::borrow(std::string& error) {
    if (Process::current_thread() != nullptr) {
        error = "the calling host thread already runs guest code; use call_on_current";
        return nullptr;
    }
    auto command = std::make_shared<Command>();
    command->kind = Command::Kind::SpawnCarrier;
    Response response = impl_->submit(std::move(command));
    if (!response.ok) {
        error = std::move(response.error);
        return nullptr;
    }

    std::shared_ptr<ParkedCarrier> record;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        impl_->carrier_cv.wait_for(lock, kCarrierParkTimeout,
                                   [&] { return !impl_->available.empty() || impl_->finished; });
        if (impl_->available.empty()) {
            error = impl_->finished ? "zbhost exited" : "guest carrier did not park within 10000 ms";
            return nullptr;
        }
        record = impl_->available.front();
        impl_->available.pop_front();
        record->listed = false;
        record->state = ParkedCarrier::State::Leased;
        record->thread->leased_carrier.store(true, std::memory_order_release);
        record->thread->wake();
    }

    std::unique_ptr<GuestThread> borrower = impl_->process.create_borrower(*record->thread);
    if (!borrower) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        record->thread->leased_carrier.store(false, std::memory_order_release);
        record->state = ParkedCarrier::State::Released;
        record->thread->wake();
        error = "no Dynarmic processor id is available for a borrower";
        return nullptr;
    }
    auto state = std::make_unique<Carrier::State>();
    state->impl = impl_.get();
    state->parked = std::move(record);
    state->borrower = std::move(borrower);
    state->owner = std::this_thread::get_id();
    return std::unique_ptr<Carrier>(new Carrier(std::move(state)));
}

GuestMemory& LibraryRuntime::memory() {
    return impl_->process.memory();
}

Process& LibraryRuntime::process() {
    return impl_->process;
}

std::vector<std::string> LibraryRuntime::mapped_file_paths() const {
    return impl_->process.mapped_file_paths();
}

void LibraryRuntime::add_path_alias(std::string guest_prefix, std::string host_prefix) {
    impl_->process.add_path_alias(std::move(guest_prefix), std::move(host_prefix));
}

const zb_service_api& LibraryRuntime::service_api() const {
    return impl_->api;
}

std::size_t LibraryRuntime::guest_thread_count() const {
    return impl_->process.thread_count();
}

bool LibraryRuntime::is_borrower(const GuestThread& thread) const {
    return impl_->process.is_borrower(thread);
}

void LibraryRuntime::add_thread_exit_hook(Process::ThreadExitHook hook) {
    impl_->process.add_thread_exit_hook(std::move(hook));
}

LibraryRuntime::Carrier::Carrier(std::unique_ptr<State> state) : state_(std::move(state)) {}

LibraryRuntime::Carrier::~Carrier() {
    if (state_->owner != std::this_thread::get_id()) {
        log("carrier lease released on a different host thread");
        std::abort();
    }
    Impl* impl = state_->impl;
    if (state_->scratch != 0) {
        GuestCall args;
        args.regs = {state_->scratch, 0, 0, 0};
        (void)call(impl->api.free_fn, args);
    }
    GuestThread& carrier = *state_->parked->thread;
    impl->process.destroy_borrower(std::move(state_->borrower), carrier);
    // Wake under the lock: once the carrier sees Released it may exit and free its GuestThread.
    std::lock_guard<std::mutex> lock(impl->mutex);
    state_->parked->state = ParkedCarrier::State::Released;
    carrier.wake();
}

std::optional<GuestResult> LibraryRuntime::Carrier::call(std::uint32_t function, const GuestCall& args) {
    if (state_->owner != std::this_thread::get_id()) {
        log("carrier lease used on a different host thread");
        std::abort();
    }
    GuestThread* borrower = state_->borrower.get();
    GuestThread* previous = Process::current_thread();
    if (previous != nullptr && previous != borrower) {
        log("carrier lease used while the host thread runs other guest code");
        return std::nullopt;
    }
    struct HostTidGuard {
        GuestThread* thread;
        std::int32_t previous;
        HostTidGuard(GuestThread* t, std::int32_t active)
            : thread(t), previous(t->host_tid.exchange(active, std::memory_order_seq_cst)) {}
        ~HostTidGuard() { thread->host_tid.store(previous, std::memory_order_seq_cst); }
    };
    // Cache Linux TID per host thread: Carrier::call already verified state_->owner == this_thread,
    // avoiding a SYS_gettid kernel syscall on every OpenSL real-time audio callback.
    thread_local const std::int32_t t_host_tid = static_cast<std::int32_t>(::syscall(SYS_gettid));
    const HostTidGuard host_tid_guard(borrower, t_host_tid);
    Process::set_current_thread(borrower);
    if (borrower->gl_batch_addr() != 0) {
        state_->impl->process.flush_gl_batch(*borrower, /*sync_context=*/true);
    }
    auto result = state_->impl->process.call_guest(*borrower, function, args);
    if (borrower->gl_batch_addr() != 0) {
        state_->impl->process.flush_gl_batch(*borrower);
    }
    Process::set_current_thread(previous);
    return result;
}

bool LibraryRuntime::Carrier::ensure_scratch(std::string& error) {
    if (state_->scratch != 0) return true;
    GuestCall args;
    args.regs = {ZB_SERVICE_SCRATCH_SIZE, 0, 0, 0};
    const auto result = call(state_->impl->api.malloc_fn, args);
    if (!result || result->r0 == 0) {
        error = "guest malloc for the carrier scratch buffer failed";
        return false;
    }
    state_->scratch = result->r0;
    return true;
}

std::uint32_t LibraryRuntime::Carrier::load_library(const std::string& path, std::uint32_t guest_flags,
                                                    std::string& error) {
    if (!ensure_scratch(error)) return 0;
    const Invoke invoke = [this](std::uint32_t function, const GuestCall& args) { return call(function, args); };
    return state_->impl->load(invoke, state_->scratch, ZB_SERVICE_SCRATCH_SIZE, path, guest_flags, error);
}

std::uint32_t LibraryRuntime::Carrier::find_symbol(std::uint32_t handle, const std::string& name,
                                                   std::string& error) {
    if (!ensure_scratch(error)) return 0;
    const Invoke invoke = [this](std::uint32_t function, const GuestCall& args) { return call(function, args); };
    return state_->impl->symbol(invoke, state_->scratch, ZB_SERVICE_SCRATCH_SIZE, handle, name, error);
}

std::int32_t LibraryRuntime::Carrier::guest_tid() const {
    return state_->borrower->tid;
}

std::uint32_t LibraryRuntime::Carrier::guest_tls() const {
    return state_->borrower->tls();
}

void LibraryRuntime::bump_gl_epoch() {
    std::lock_guard<std::mutex> lock(impl_->gl_epoch_mutex);
    const std::uint32_t next = impl_->gl_epoch.fetch_add(1, std::memory_order_acq_rel) + 1u;
    const std::uint32_t addr = impl_->guest_gl_epoch_addr.load(std::memory_order_acquire);
    if (addr == 0) return;
    std::uint8_t* ptr = impl_->process.memory().host_ptr(addr, sizeof(std::uint32_t), kPageWrite);
    if (ptr != nullptr) {
        __atomic_store_n(reinterpret_cast<std::uint32_t*>(ptr), next, __ATOMIC_RELEASE);
    }
}

void LibraryRuntime::bump_gl_delete_epoch() {
    std::lock_guard<std::mutex> lock(impl_->gl_epoch_mutex);
    impl_->gl_delete_epoch.fetch_add(1, std::memory_order_acq_rel);
    if (impl_->guest_gl_epochs_split.load(std::memory_order_acquire)) {
        const std::uint32_t addr = impl_->guest_gl_epoch_addr.load(std::memory_order_acquire);
        if (addr == 0) return;
        std::uint8_t* ptr =
            impl_->process.memory().host_ptr(addr, sizeof(zb_gl_epochs), kPageRead | kPageWrite);
        if (ptr != nullptr) {
            auto* ep = reinterpret_cast<zb_gl_epochs*>(ptr);
            __atomic_fetch_add(&ep->prog_delete_epoch, 1u, __ATOMIC_RELEASE);
            __atomic_fetch_add(&ep->delete_epoch, 1u, __ATOMIC_RELEASE);
        }
        return;
    }
    const std::uint32_t addr = impl_->guest_gl_delete_epoch_addr.load(std::memory_order_acquire);
    if (addr == 0) return;
    std::uint8_t* ptr = impl_->process.memory().host_ptr(addr, sizeof(std::uint32_t), kPageRead | kPageWrite);
    if (ptr != nullptr) {
        __atomic_fetch_add(reinterpret_cast<std::uint32_t*>(ptr), 1u, __ATOMIC_RELEASE);
    }
}

}  // namespace zb
