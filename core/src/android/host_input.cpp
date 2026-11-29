#include "zb/host_input.h"

#include <cstring>

#include "zb/guest_memory.h"
#include "zb/input_hostcalls.h"
#include "zb/log.h"
#include "zb/runtime_report.h"

namespace zb {

namespace {

inline void* as_pointer(std::uint64_t value) {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(value));
}

inline std::uint64_t from_pointer(const void* value) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(value));
}

}  // namespace

std::uint32_t HostInput::add_queue(void* queue) {
    if (queue == nullptr) return 0;
    return queues_.add(from_pointer(queue));
}

std::size_t HostInput::remove_queue(std::uint32_t handle) {
    const std::optional<std::uint64_t> value = queues_.remove(handle);
    if (!value) return 0;
    std::size_t outstanding = 0;
    std::vector<std::uint32_t> orphans;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        attachments_.erase(handle);
        for (const auto& [event, owner] : live_events_) {
            if (owner == handle) orphans.push_back(event);
        }
        for (std::uint32_t event : orphans) {
            live_events_.erase(event);
            events_.remove(event);
        }
        outstanding = orphans.size();
    }
    if (outstanding != 0) {
        log("input queue destroyed with %zu events the guest never finished", outstanding);
        runtime_report().note_jni_detail("input-events-dropped", std::to_string(outstanding), true);
        report_queue_state();
    }
    return outstanding;
}

void* HostInput::queue_for(std::uint32_t handle) const {
    const std::optional<std::uint64_t> value = queues_.get(handle);
    return value && *value != 0 ? as_pointer(*value) : nullptr;
}

const void* HostInput::live_event(std::uint32_t handle) const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (live_events_.count(handle) == 0) return nullptr;
    }
    const std::optional<std::uint64_t> value = events_.get(handle);
    return value && *value != 0 ? as_pointer(*value) : nullptr;
}

void* HostInput::live_queue(std::uint32_t handle) const {
    return queue_for(handle);
}

void HostInput::report_queue_state() {
    std::size_t gotten;
    std::size_t pre_dispatched;
    std::size_t finished;
    std::size_t released;
    std::size_t outstanding;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        gotten = events_gotten_;
        pre_dispatched = events_pre_dispatched_;
        finished = events_finished_;
        released = events_released_;
        outstanding = live_events_.size();
    }
    runtime_report().note_jni_detail(
        "input-queue", "get=" + std::to_string(gotten) +
                           " pre-dispatched=" + std::to_string(pre_dispatched) +
                           " finish=" + std::to_string(finished) +
                           " release=" + std::to_string(released) +
                           " outstanding=" + std::to_string(outstanding), true);
}

std::optional<HostInput::Ready> HostInput::ready_on(std::uint64_t real_looper) {
    if (real_looper == 0) return std::nullopt;
    std::vector<std::uint32_t> candidates;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [handle, loopers] : attachments_) {
            const auto entry = loopers.find(real_looper);
            if (entry != loopers.end() && !entry->second.announced) candidates.push_back(handle);
        }
    }
    // The backend is asked outside the lock: it is the platform, and nothing guest-facing should
    // wait on this unit's own mutex.
    for (const auto handle : candidates) {
        void* queue = queue_for(handle);
        if (queue == nullptr) continue;
        if (backend_.queue_has_events(queue) <= 0) continue;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto queue_entry = attachments_.find(handle);
        if (queue_entry == attachments_.end()) continue;
        const auto entry = queue_entry->second.find(real_looper);
        if (entry == queue_entry->second.end() || entry->second.announced) continue;
        Attachment& attachment = entry->second;
        attachment.announced = true;
        return Ready{attachment.ident, attachment.data};
    }
    return std::nullopt;
}

bool HostInput::accept_platform_ready(std::uint64_t real_looper, std::int32_t ident,
                                      std::uint32_t data) {
    std::lock_guard<std::mutex> lock(mutex_);
    Attachment* match = nullptr;
    for (auto& entry : attachments_) {
        const auto found = entry.second.find(real_looper);
        if (found == entry.second.end() || found->second.ident != ident ||
            found->second.data != data) {
            continue;
        }
        // Without a unique match, let the guest handle the platform result as usual.
        if (match != nullptr) return true;
        match = &found->second;
    }
    if (match == nullptr) return true;
    if (match->announced) return false;
    match->announced = true;
    return true;
}

bool HostInput::reject(const char* function, std::uint32_t handle) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++rejections_;
        if (first_rejection_.empty()) {
            first_rejection_ = std::string(function) + " handle " + std::to_string(handle);
            runtime_report().note_jni_detail("input-rejected", first_rejection_, true);
        }
    }
    log("input call %s rejected: handle %u is not live", function, handle);
    return true;
}

bool HostInput::handle_host_call(std::uint32_t index, GuestThread& thread) {
    if (index < ZB_INPUT_HC_FIRST || index > ZB_INPUT_HC_LAST) return false;
    auto& regs = thread.regs();
    switch (index) {
    case ZB_INPUT_HC_AInputQueue_hasEvents: {
        const std::uint32_t bad = regs[0];
        void* queue = live_queue(bad);
        if (queue == nullptr) { regs[0] = 0; return reject("AInputQueue_hasEvents", bad); }
        regs[0] = static_cast<std::uint32_t>(backend_.queue_has_events(queue));
        return true;
    }
    case ZB_INPUT_HC_AInputQueue_getEvent: {
        const std::uint32_t bad = regs[0];
        void* queue = live_queue(bad);
        if (queue == nullptr) { regs[0] = static_cast<std::uint32_t>(-1); return reject("AInputQueue_getEvent", bad); }
        // The guest gets the event as a handle written through its own pointer, which must be
        // writable before the backend is asked for an event we would then have to drop.
        std::uint8_t* out = runtime_.memory().host_ptr(regs[1], 4, kPageRead | kPageWrite);
        if (out == nullptr) {
            regs[0] = static_cast<std::uint32_t>(-1);
            return reject("AInputQueue_getEvent output", regs[1]);
        }
        std::int32_t status = 0;
        void* event = backend_.queue_get_event(queue, status);
        std::uint32_t handle = 0;
        if (event != nullptr) {
            handle = events_.add(from_pointer(event));
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (event != nullptr) {
                live_events_[handle] = bad;
                ++events_gotten_;
            }
            // Always clear `announced` when AInputQueue_getEvent is called (even if the queue is
            // empty or drained) so subsequent events will re-announce and input can never stall.
            const auto attachment = attachments_.find(bad);
            if (attachment != attachments_.end()) {
                for (auto& entry : attachment->second) entry.second.announced = false;
            }
        }
        std::memcpy(out, &handle, sizeof handle);
        regs[0] = static_cast<std::uint32_t>(status);
        if (event != nullptr) {
            report_queue_state();
        } else {
            // How often the guest asked and there was nothing left, which is the shape of a
            // polling loop that never blocks.
            runtime_report().note_jni_detail("input-get-empty", std::to_string(status), false);
        }
        return true;
    }
    case ZB_INPUT_HC_AInputQueue_preDispatchEvent: {
        const std::uint32_t queue_handle = regs[0];
        const std::uint32_t event_handle = regs[1];
        void* queue = live_queue(queue_handle);
        if (queue == nullptr) { regs[0] = 0; return reject("AInputQueue_preDispatchEvent", queue_handle); }
        const void* event = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = live_events_.find(event_handle);
            if (it != live_events_.end() && it->second == queue_handle) {
                const std::optional<std::uint64_t> value = events_.get(event_handle);
                if (value && *value != 0) event = as_pointer(*value);
            }
        }
        if (event == nullptr) { regs[0] = 0; return reject("AInputQueue_preDispatchEvent event", event_handle); }
        const std::int32_t handled = backend_.queue_pre_dispatch(queue, const_cast<void*>(event));
        // A pre-dispatched event belongs to the framework now (the soft keyboard path): the guest
        // must not finish it, so its handle ends here.
        if (handled != 0) {
            bool removed = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = live_events_.find(event_handle);
                if (it != live_events_.end() && it->second == queue_handle) {
                    live_events_.erase(it);
                    events_.remove(event_handle);
                    ++events_pre_dispatched_;
                    removed = true;
                }
            }
            if (removed) report_queue_state();
        }
        regs[0] = static_cast<std::uint32_t>(handled);
        return true;
    }
    case ZB_INPUT_HC_AInputQueue_finishEvent: {
        const std::uint32_t queue_handle = regs[0];
        const std::uint32_t event_handle = regs[1];
        const std::int32_t handled = static_cast<std::int32_t>(regs[2]);
        void* queue = live_queue(queue_handle);
        if (queue == nullptr) { regs[0] = 0; return reject("AInputQueue_finishEvent", queue_handle); }
        void* event = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = live_events_.find(event_handle);
            if (it != live_events_.end() && it->second == queue_handle) {
                live_events_.erase(it);
                const std::optional<std::uint64_t> value = events_.remove(event_handle);
                if (value && *value != 0) {
                    event = as_pointer(*value);
                    ++events_finished_;
                }
            }
        }
        if (event == nullptr) { regs[0] = 0; return reject("AInputQueue_finishEvent event", event_handle); }
        backend_.queue_finish_event(queue, event, handled);
        report_queue_state();
        regs[0] = 0;
        return true;
    }
    case ZB_INPUT_HC_AInputEvent_release: {
        const std::uint32_t event_handle = regs[0];
        bool removed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = live_events_.find(event_handle);
            if (it != live_events_.end()) {
                live_events_.erase(it);
                const std::optional<std::uint64_t> value = events_.remove(event_handle);
                if (value && *value != 0) {
                    ++events_released_;
                    removed = true;
                }
            }
        }
        if (!removed) { regs[0] = 0; return reject("AInputEvent_release", event_handle); }
        report_queue_state();
        regs[0] = 0;
        return true;
    }
    case ZB_INPUT_HC_AInputQueue_attachLooper: {
        const std::uint32_t queue_handle = regs[0];
        void* queue = live_queue(queue_handle);
        if (queue == nullptr) { regs[0] = 0; return reject("AInputQueue_attachLooper", queue_handle); }
        // AAPCS32: r0=queue, r1=looper, r2=ident, r3=callback, [sp+0]=data (5th argument).
        std::uint32_t guest_data = 0;
        const std::uint8_t* stack_arg = runtime_.memory().host_ptr(regs[13], 4, kPageRead);
        if (stack_arg == nullptr) {
            regs[0] = 0;
            return reject("AInputQueue_attachLooper stack", regs[13]);
        }
        std::memcpy(&guest_data, stack_arg, sizeof guest_data);
        std::uint64_t real_looper = 0;
        const bool ready = real_looper_ ? real_looper_(thread, regs[1], real_looper) : false;
        if (!ready) {
            runtime_report().note_jni_detail("input-attach", "no real looper on this thread", true);
            log("AInputQueue_attachLooper: this thread has no real looper, so the queue will not "
                "deliver");
        }
        if (regs[3] != 0) {
            // The guest wants its own callback run by the looper. Unity's glue passes none and
            // polls for the ident instead, which is the path served here; a callback would need
            // the looper's nested re-entry and is recorded rather than silently ignored.
            runtime_report().note_jni_detail("input-attach", "guest callback is not served yet", true);
        }
        // The guest's data travels as an opaque value and comes back from the poll unchanged, so
        // the guest recognizes its own source. Nothing of the host crosses here.
        backend_.queue_attach_looper(queue, static_cast<std::int32_t>(regs[2]),
                                     reinterpret_cast<void*>(static_cast<std::uintptr_t>(guest_data)), real_looper);
        if (real_looper != 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            attachments_[queue_handle].insert_or_assign(
                real_looper, Attachment{static_cast<std::int32_t>(regs[2]), guest_data});
        }
        char detail[192];
        std::snprintf(detail, sizeof detail,
                      "ident %u looper 0x%08x owner-tid %d caller-tid %d data 0x%08x%s", regs[2],
                      regs[1], looper_owner_ ? looper_owner_(regs[1]) : 0, thread.tid, guest_data,
                      real_looper != 0 ? "" : " (no real looper)");
        runtime_report().note_jni_detail("input-attach", detail, true);
        regs[0] = 0;
        return true;
    }
    case ZB_INPUT_HC_AInputQueue_detachLooper: {
        const std::uint32_t bad = regs[0];
        void* queue = live_queue(bad);
        if (queue == nullptr) { regs[0] = 0; return reject("AInputQueue_detachLooper", bad); }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            attachments_.erase(regs[0]);
        }
        backend_.queue_detach_looper(queue);
        regs[0] = 0;
        return true;
    }
    // The JNI conversions hand a Java object to or from native code. A guest that asks for one
    // would receive a host jobject, which it cannot use; it is told there is none, which is what
    // a device without that API level answers.
    case ZB_INPUT_HC_AInputEvent_toJava:
    case ZB_INPUT_HC_AInputQueue_fromJava:
    case ZB_INPUT_HC_AKeyEvent_fromJava:
    case ZB_INPUT_HC_AMotionEvent_fromJava:
        runtime_report().note_jni_detail("input-unsupported", "JNI event conversion", false);
        regs[0] = 0;
        return true;

#include "gen/input_dispatch.inc"

    default:
        return false;
    }
}

}  // namespace zb
