// PAI northbound API - coroutine runtime.
//
// Everything user-visible in PAI runs on one RunLoop thread. Driver
// notifications arrive on driver threads and are marshalled onto the loop, so
// application coroutines never need locks.
// SPDX-License-Identifier: Apache-2.0
module;

#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

export module pai:async;

export namespace pai {

using Clock = std::chrono::steady_clock;

template <class T = void>
class [[nodiscard]] Task;

namespace detail {

template <class T>
struct TaskResult {
    std::variant<std::monostate, T, std::exception_ptr> value;

    template <class U>
    void return_value(U&& v) { value.template emplace<1>(std::forward<U>(v)); }
    void unhandled_exception() noexcept { value.template emplace<2>(std::current_exception()); }
    T take() {
        if (value.index() == 2) std::rethrow_exception(std::get<2>(value));
        return std::move(std::get<1>(value));
    }
};

template <>
struct TaskResult<void> {
    std::exception_ptr error;
    void return_void() noexcept {}
    void unhandled_exception() noexcept { error = std::current_exception(); }
    void take() {
        if (error) std::rethrow_exception(error);
    }
};

template <class T>
struct TaskPromise : TaskResult<T> {
    std::coroutine_handle<> continuation = std::noop_coroutine();

    Task<T> get_return_object() noexcept;
    std::suspend_always initial_suspend() noexcept { return {}; }

    struct FinalAwaiter {
        bool await_ready() const noexcept { return false; }
        std::coroutine_handle<> await_suspend(std::coroutine_handle<TaskPromise> h) noexcept {
            return h.promise().continuation;
        }
        void await_resume() const noexcept {}
    };
    FinalAwaiter final_suspend() noexcept { return {}; }
};

}  // namespace detail

// Lazily started, single-awaiter coroutine. Ownership of the frame stays with
// the Task object; awaiting it starts it and resumes the awaiter on completion.
template <class T>
class [[nodiscard]] Task {
public:
    using promise_type = detail::TaskPromise<T>;
    using Handle = std::coroutine_handle<promise_type>;

    Task() = default;
    explicit Task(Handle h) noexcept : h_(h) {}
    Task(Task&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    Task& operator=(Task&& o) noexcept {
        if (this != &o) {
            if (h_) h_.destroy();
            h_ = std::exchange(o.h_, {});
        }
        return *this;
    }
    Task(const Task&) = delete("a Task owns its coroutine frame; move it instead");
    Task& operator=(const Task&) = delete("a Task owns its coroutine frame; move it instead");
    ~Task() {
        if (h_) h_.destroy();
    }

    bool valid() const noexcept { return static_cast<bool>(h_); }

    auto operator co_await() && noexcept {
        struct Awaiter {
            Handle h;
            bool await_ready() const noexcept { return !h || h.done(); }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<> cont) noexcept {
                h.promise().continuation = cont;
                return h;
            }
            T await_resume() { return h.promise().take(); }
        };
        return Awaiter{h_};
    }

private:
    Handle h_;
};

namespace detail {
template <class T>
Task<T> TaskPromise<T>::get_return_object() noexcept {
    return Task<T>{std::coroutine_handle<TaskPromise<T>>::from_promise(*this)};
}

// Fire-and-forget wrapper used by RunLoop::spawn. Destroys itself on completion.
struct Detached {
    struct promise_type {
        Detached get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};
}  // namespace detail

class RunLoop {
public:
    using TimerId = std::uint64_t;

    RunLoop() = default;
    RunLoop(const RunLoop&) = delete;
    RunLoop& operator=(const RunLoop&) = delete;

    // Thread safe: enqueue work for the loop thread.
    void post(std::function<void()> fn) {
        {
            std::lock_guard lk(mu_);
            ready_.push_back(std::move(fn));
        }
        cv_.notify_one();
    }
    void post(std::coroutine_handle<> h) {
        post([h] { h.resume(); });
    }

    // Thread safe: run `fn` on the loop at `when`. Returns an id for cancel().
    TimerId schedule_at(Clock::time_point when, std::function<void()> fn) {
        TimerId id;
        {
            std::lock_guard lk(mu_);
            id = ++next_timer_;
            timers_.emplace(std::pair{when, id}, std::move(fn));
        }
        cv_.notify_one();
        return id;
    }
    TimerId schedule_after(Clock::duration d, std::function<void()> fn) {
        return schedule_at(Clock::now() + d, std::move(fn));
    }
    void cancel(TimerId id) {
        std::lock_guard lk(mu_);
        std::erase_if(timers_, [id](const auto& kv) { return kv.first.second == id; });
    }

    // Start a detached coroutine on the loop. The Task is moved into the frame.
    void spawn(Task<void> task) {
        post([this, t = std::make_shared<Task<void>>(std::move(task))]() mutable {
            launch(std::move(*t));
        });
    }

    // Named rather than function-local: GCC 15 crashes exporting local
    // classes of non-template member functions from a module.
    struct SleepAwaiter {
        RunLoop* loop;
        Clock::duration d;
        bool await_ready() const noexcept { return d <= Clock::duration::zero(); }
        void await_suspend(std::coroutine_handle<> h) {
            loop->schedule_after(d, [h] { h.resume(); });
        }
        void await_resume() const noexcept {}
    };
    struct ScheduleAwaiter {
        RunLoop* loop;
        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h) { loop->post(h); }
        void await_resume() const noexcept {}
    };

    SleepAwaiter sleep_for(Clock::duration d) { return {this, d}; }

    // Hop onto the loop thread (useful when called from foreign threads).
    ScheduleAwaiter schedule() { return {this}; }

    // Process work until stop() is called.
    void run() {
        loop_thread_ = std::this_thread::get_id();
        std::unique_lock lk(mu_);
        stopped_ = false;
        while (!stopped_) {
            const auto now = Clock::now();
            if (!timers_.empty() && timers_.begin()->first.first <= now) {
                auto node = timers_.extract(timers_.begin());
                lk.unlock();
                node.mapped()();
                lk.lock();
                continue;
            }
            if (!ready_.empty()) {
                auto fn = std::move(ready_.front());
                ready_.pop_front();
                lk.unlock();
                fn();
                lk.lock();
                continue;
            }
            if (timers_.empty()) {
                cv_.wait(lk);
            } else {
                cv_.wait_until(lk, timers_.begin()->first.first);
            }
        }
    }

    void stop() {
        post([this] { stopped_ = true; });
    }

    bool on_loop_thread() const noexcept { return std::this_thread::get_id() == loop_thread_; }

    // Run the loop until `task` finishes and return its result.
    template <class T>
    T block_on(Task<T> task) {
        std::optional<std::conditional_t<std::is_void_v<T>, std::monostate, T>> result;
        std::exception_ptr error;
        spawn([](RunLoop& self, Task<T> t, auto& out, std::exception_ptr& err) -> Task<void> {
            try {
                if constexpr (std::is_void_v<T>) {
                    co_await std::move(t);
                    out.emplace();
                } else {
                    out.emplace(co_await std::move(t));
                }
            } catch (...) {
                err = std::current_exception();
            }
            self.stop();
        }(*this, std::move(task), result, error));
        run();
        if (error) std::rethrow_exception(error);
        if constexpr (!std::is_void_v<T>) return std::move(*result);
    }

private:
    static detail::Detached launch(Task<void> t) { co_await std::move(t); }

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> ready_;
    std::map<std::pair<Clock::time_point, TimerId>, std::function<void()>> timers_;
    TimerId next_timer_ = 0;
    bool stopped_ = false;
    std::thread::id loop_thread_{};
};

// Await all tasks; results are returned in order.
template <class T>
Task<std::vector<T>> when_all(RunLoop& loop, std::vector<Task<T>> tasks) {
    struct State {
        std::vector<std::optional<T>> results;
        std::size_t remaining = 0;
        std::coroutine_handle<> waiter;
    };
    auto st = std::make_shared<State>();
    st->results.resize(tasks.size());
    st->remaining = tasks.size();
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        loop.spawn([](std::shared_ptr<State> s, std::size_t idx, Task<T> t) -> Task<void> {
            s->results[idx].emplace(co_await std::move(t));
            if (--s->remaining == 0 && s->waiter) s->waiter.resume();
        }(st, i, std::move(tasks[i])));
    }
    struct Awaiter {
        std::shared_ptr<State> s;
        bool await_ready() const noexcept { return s->remaining == 0; }
        void await_suspend(std::coroutine_handle<> h) noexcept { s->waiter = h; }
        void await_resume() const noexcept {}
    };
    co_await Awaiter{st};
    std::vector<T> out;
    out.reserve(st->results.size());
    for (auto& r : st->results) out.push_back(std::move(*r));
    co_return out;
}

}  // namespace pai
