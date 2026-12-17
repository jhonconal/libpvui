#ifndef PVU_HPP
#define PVU_HPP

#include "pvu.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pvu {

class Error : public std::runtime_error {
public:
    explicit Error(pvu_status_t code, const std::string& msg = "")
        : std::runtime_error(msg.empty() ? ("pvu error: " + std::to_string(static_cast<int>(code))) : msg)
        , code_(code) {}

    pvu_status_t code() const noexcept { return code_; }

private:
    pvu_status_t code_;
};

class Snapshot {
public:
    Snapshot() = default;

    explicit Snapshot(const pvu_snapshot_t* raw_to_clone) {
        if (raw_to_clone) {
            pvu_snapshot_t* cloned = nullptr;
            pvu_status_t st = pvu_snapshot_clone(raw_to_clone, &cloned);
            if (st != PVU_OK) {
                throw Error(st, "pvu_snapshot_clone failed");
            }
            ptr_.reset(cloned);
        }
    }

    static Snapshot adopt(pvu_snapshot_t* owned) noexcept {
        Snapshot s;
        s.ptr_.reset(owned);
        return s;
    }

    const pvu_snapshot_t* get() const noexcept { return ptr_.get(); }
    const pvu_snapshot_t* operator->() const noexcept { return ptr_.get(); }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    const pvu_item_snapshot_t& aggregate() const {
        if (!ptr_) {
            throw Error(PVU_ERR_INVALID_STATE, "empty Snapshot");
        }
        return ptr_->aggregate;
    }

    std::vector<pvu_item_snapshot_t> items() const {
        if (!ptr_ || !ptr_->items || ptr_->item_count == 0) {
            return {};
        }
        return std::vector<pvu_item_snapshot_t>(ptr_->items, ptr_->items + ptr_->item_count);
    }

private:
    struct Deleter {
        void operator()(pvu_snapshot_t* p) const noexcept { pvu_snapshot_free(p); }
    };
    std::unique_ptr<pvu_snapshot_t, Deleter> ptr_;
};

class Item {
public:
    explicit Item(pvu_item_t raw = nullptr) noexcept : raw_(raw) {}

    void set_total(uint64_t total, bool size_known = true) { check(pvu_item_set_total(raw_, total, size_known)); }
    void set_current(uint64_t current) { check(pvu_item_set_current(raw_, current)); }
    void advance(uint64_t delta) { check(pvu_item_advance(raw_, delta)); }
    void set_buffered(uint64_t unconsumed) { check(pvu_item_set_buffered(raw_, unconsumed)); }
    void set_ratios(double buffer_fill_ratio, double in_out_ratio) {
        check(pvu_item_set_ratios(raw_, buffer_fill_ratio, in_out_ratio));
    }
    void set_label(std::string_view label) {
        std::string tmp(label);
        check(pvu_item_set_label(raw_, tmp.c_str()));
    }
    void finish() { check(pvu_item_finish(raw_)); }
    void fail(pvu_status_t err, int32_t os_errno = 0, std::string_view msg = {}) {
        std::string tmp(msg);
        check(pvu_item_fail(raw_, err, os_errno, tmp.empty() ? nullptr : tmp.c_str()));
    }

    pvu_item_t native_handle() const noexcept { return raw_; }

private:
    static void check(pvu_status_t st) {
        if (st != PVU_OK) {
            throw Error(st);
        }
    }
    pvu_item_t raw_{nullptr};
};

class Session {
public:
    using EventCallback = std::function<void(pvu_event_type_t type, uint64_t item_id, const pvu_snapshot_t& snap)>;

    explicit Session(std::string_view name = "", uint32_t emit_interval_ms = 100) {
        pvu_session_config_t cfg;
        pvu_session_config_init(&cfg);
        std::string name_str(name);
        cfg.session_name = name_str.empty() ? nullptr : name_str.c_str();
        cfg.emit_interval_ms = emit_interval_ms;

        pvu_session_t raw = nullptr;
        pvu_status_t st = pvu_session_create(&cfg, &raw);
        if (st != PVU_OK) {
            throw Error(st, "pvu_session_create failed");
        }
        handle_.reset(raw);
    }

    explicit Session(const pvu_session_config_t& cfg) {
        pvu_session_t raw = nullptr;
        pvu_status_t st = pvu_session_create(&cfg, &raw);
        if (st != PVU_OK) {
            throw Error(st, "pvu_session_create failed");
        }
        handle_.reset(raw);
    }

    ~Session() {
        // Destroy handle BEFORE listeners_ so any in-flight callbacks finish safely.
        handle_.reset();
        listeners_.clear();
    }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    Session(Session&& other) noexcept
        : listeners_(std::move(other.listeners_))
        , handle_(std::move(other.handle_)) {}

    Session& operator=(Session&& other) noexcept {
        if (this != &other) {
            handle_.reset();
            listeners_.clear();
            listeners_ = std::move(other.listeners_);
            handle_ = std::move(other.handle_);
        }
        return *this;
    }

    Item add_item(std::string_view label,
                  std::optional<uint64_t> total = std::nullopt,
                  pvu_unit_t unit = PVU_UNIT_BYTES,
                  std::string_view resource_path = {}) {
        pvu_item_config_t cfg;
        pvu_item_config_init(&cfg);
        std::string label_str(label);
        std::string path_str(resource_path);
        cfg.label = label_str.c_str();
        cfg.resource_path = path_str.empty() ? nullptr : path_str.c_str();
        cfg.unit = unit;
        cfg.size_known = total.has_value();
        cfg.total = total.value_or(0);

        pvu_item_t raw_item = nullptr;
        pvu_status_t st = pvu_session_add_item(handle_.get(), &cfg, &raw_item);
        if (st != PVU_OK) {
            throw Error(st);
        }
        return Item(raw_item);
    }

    void remove_item(const Item& item) {
        pvu_status_t st = pvu_session_remove_item(handle_.get(), item.native_handle());
        if (st != PVU_OK) {
            throw Error(st);
        }
    }

    uint64_t on_event(EventCallback cb) {
        auto holder = std::make_unique<EventCallback>(std::move(cb));
        uint64_t id = 0;
        pvu_status_t st = pvu_session_add_listener(
            handle_.get(),
            [](const pvu_event_t* ev, void* ctx) {
                auto* fn = static_cast<EventCallback*>(ctx);
                if (fn && *fn && ev && ev->snapshot) {
                    (*fn)(ev->type, ev->affected_item_id, *ev->snapshot);
                }
            },
            holder.get(),
            &id);
        if (st != PVU_OK) {
            throw Error(st);
        }
        listeners_.emplace_back(id, std::move(holder));
        return id;
    }

    void remove_listener(uint64_t listener_id) {
        pvu_status_t st = pvu_session_remove_listener(handle_.get(), listener_id);
        if (st != PVU_OK) {
            throw Error(st);
        }
        for (auto it = listeners_.begin(); it != listeners_.end(); ++it) {
            if (it->first == listener_id) {
                listeners_.erase(it);
                break;
            }
        }
    }

    Snapshot take_snapshot() const {
        pvu_snapshot_t* raw = nullptr;
        pvu_status_t st = pvu_session_take_snapshot(handle_.get(), &raw);
        if (st != PVU_OK) {
            throw Error(st);
        }
        return Snapshot::adopt(raw);
    }

    void pause() { check(pvu_session_pause(handle_.get())); }
    void resume() { check(pvu_session_resume(handle_.get())); }
    void cancel() { check(pvu_session_cancel(handle_.get())); }
    bool is_cancelled() const noexcept { return pvu_session_is_cancelled(handle_.get()); }
    bool is_paused() const noexcept { return pvu_session_is_paused(handle_.get()); }
    void set_rate_limit(double limit_per_sec) { check(pvu_session_set_rate_limit(handle_.get(), limit_per_sec)); }
    void set_emit_interval_ms(uint32_t interval_ms) {
        check(pvu_session_set_emit_interval_ms(handle_.get(), interval_ms));
    }
    pvu_status_t wait_if_paused(int32_t timeout_ms) {
        return pvu_session_wait_if_paused(handle_.get(), timeout_ms);
    }
    pvu_status_t throttle_acquire(uint64_t units) {
        return pvu_session_throttle_acquire(handle_.get(), units);
    }
    void finish() { check(pvu_session_finish(handle_.get())); }

    uint64_t attach_ndjson_fd(int fd) {
        uint64_t id = 0;
        check(pvu_sink_ndjson_attach_fd(handle_.get(), fd, &id));
        return id;
    }

    uint64_t attach_ndjson_socket(std::string_view unix_socket_path) {
        std::string tmp(unix_socket_path);
        uint64_t id = 0;
        check(pvu_sink_ndjson_attach_socket(handle_.get(), tmp.c_str(), &id));
        return id;
    }

    uint64_t attach_ndjson_duplex_socket(std::string_view unix_socket_path) {
        std::string tmp(unix_socket_path);
        uint64_t id = 0;
        check(pvu_sink_ndjson_attach_duplex_socket(handle_.get(), tmp.c_str(), &id));
        return id;
    }

    pvu_session_t native_handle() const noexcept { return handle_.get(); }

private:
    static void check(pvu_status_t st) {
        if (st != PVU_OK) {
            throw Error(st);
        }
    }

    struct Deleter {
        void operator()(pvu_session_t s) const noexcept { pvu_session_destroy(s); }
    };

    // Declared BEFORE handle_ as an extra safeguard on destruction order.
    std::vector<std::pair<uint64_t, std::unique_ptr<EventCallback>>> listeners_;
    std::unique_ptr<pvu_session_s, Deleter> handle_;
};

class ScopedTask {
public:
    explicit ScopedTask(Item item) noexcept : item_(item) {}
    ~ScopedTask() {
        if (!closed_) {
            try {
                item_.finish();
            } catch (...) {
            }
        }
    }

    ScopedTask(const ScopedTask&) = delete;
    ScopedTask& operator=(const ScopedTask&) = delete;

    Item& item() noexcept { return item_; }
    void finish() {
        closed_ = true;
        item_.finish();
    }
    void fail(pvu_status_t err, int32_t os_errno = 0, std::string_view msg = {}) {
        closed_ = true;
        item_.fail(err, os_errno, msg);
    }

private:
    Item item_;
    bool closed_{false};
};

} // namespace pvu

#endif /* PVU_HPP */
