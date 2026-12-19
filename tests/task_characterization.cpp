#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <expected>
#include <memory>
#include <memory_resource>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

import modern.runtime;

using namespace std::chrono_literals;

namespace
{
class async_test_executor
{
public:
  template<class F>
  void execute(F&& operation)
  {
    std::thread(std::forward<F>(operation)).detach();
  }

  std::pmr::memory_resource* resource() const noexcept
  {
    return std::pmr::get_default_resource();
  }
};

// Rejects every execute() at dispatch time. Scheduler rejections must surface
// through the task pipeline (inline fallback for continuations, exceptions
// from submit) instead of terminating, silently retrying, or hanging.
class rejecting_executor
{
public:
  explicit rejecting_executor(std::atomic<int>* rejections)
    : rejections_(rejections)
  {
  }

  template<class F>
  void execute(F&&)
  {
    rejections_->fetch_add(1);
    throw std::runtime_error("scheduler rejected the operation");
  }

  std::pmr::memory_resource* resource() const noexcept
  {
    return std::pmr::get_default_resource();
  }

private:
  std::atomic<int>* rejections_;
};

void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}

class allocation_resource final : public std::pmr::memory_resource
{
public:
  std::atomic<std::size_t> allocations{0};
private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override
  {
    ++allocations;
    return std::pmr::new_delete_resource()->allocate(bytes, alignment);
  }
  void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override
  {
    std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
  {
    return this == &other;
  }
};

struct counted_inline_executor
{
  std::pmr::memory_resource* allocator;
  auto resource() const noexcept { return allocator; }
  template<class F> void execute(F&& function) { function(); }
};

void test_small_submit_allocations()
{
  allocation_resource resource;
  modern::scheduler executor{std::make_shared<counted_inline_executor>(&resource)};
  auto submitted = modern::submit(executor, &resource, [] { return 21; });
  require(resource.allocations == 1, "small submit allocated beyond its shared state");
  auto result = std::move(submitted).then([](int value) { return value * 2; });
  require(result.get() == 42, "inline continuation result changed");
  // Three shared states plus the composition frame. Inline completion makes
  // this independent of queue growth and await-registration races.
#if MODERN_RUNTIME_INLINE_CALLABLE_BYTES >= 48
  require(resource.allocations == 4, "small continuation allocated callable storage");
#endif
}

modern::task<int> coroutine_pipeline(modern::thread_pool& pool)
{
  auto value = co_await modern::submit(pool, [] { return 20; })
    .then([](int input) { return input + 1; });
  co_return value * 2;
}

modern::task<int> nested_coroutine(modern::thread_pool& pool)
{
  co_return co_await coroutine_pipeline(pool);
}

modern::task<void> race_waiter(modern::scheduler executor, std::atomic<int>& completed)
{
  co_await modern::submit(executor, [] {});
  completed.fetch_add(1, std::memory_order_relaxed);
}

void test_composition(modern::thread_pool& pool)
{
  require(nested_coroutine(pool).get() == 42, "mixed coroutine pipeline failed");

  auto flattened = modern::submit(pool, [] { return 21; })
    .then([&pool](int value)
    {
      return modern::submit(pool, [value] { return value * 2; });
    });
  static_assert(std::same_as<decltype(flattened), modern::task<int>>);
  require(flattened.get() == 42, "then did not flatten task result");

  auto recovered = modern::submit(pool, []() -> int
    {
      throw std::runtime_error("failure");
    })
    .catching([&pool](std::exception_ptr)
    {
      return modern::submit(pool, [] { return 42; });
    });
  require(recovered.get() == 42, "async catching did not flatten");

  bool cleanup = false;
  auto finalized = modern::submit(pool, [] { return 42; })
    .finally([&pool, &cleanup]() -> modern::task<void>
    {
      co_await modern::submit(pool, [&cleanup] { cleanup = true; });
    });
  require(finalized.get() == 42 && cleanup, "async finally failed");

  bool preserved = false;
  try
  {
    modern::submit(pool, []() -> int { throw std::logic_error("original"); })
      .finally([] {})
      .get();
  }
  catch (const std::logic_error& error)
  {
    preserved = std::string{error.what()} == "original";
  }
  require(preserved, "finally did not preserve the original exception");
}

void test_suspended_handler_lifetimes()
{
  for (int kind = 0; kind < 6; ++kind)
  {
    modern::sync::manual_reset_event started, release;
    modern::thread_pool pool{1};
    auto handler = [&, owned = std::make_unique<int>(42)](auto...) -> modern::task<int>
    {
      co_await modern::submit(pool, [&] { started.set(); release.wait(); });
      co_return *owned;
    };
    modern::task<int> result;
    if (kind == 0)
      result = modern::submit(pool, [] { return 1; }).then(std::move(handler));
    else if (kind == 1)
      result = modern::submit(pool, [] {}).then(std::move(handler));
    else if (kind == 2)
      result = modern::submit(pool, []() -> int { throw std::runtime_error("parent"); })
        .catching(std::move(handler));
    else if (kind == 3)
      result = modern::submit(pool, [] { return 42; })
        .finally([&, owned = std::make_unique<int>(42)]() -> modern::task<void>
        {
          co_await modern::submit(pool, [&] { started.set(); release.wait(); });
          require(*owned == 42, "async finally lost its closure");
        });
    else if (kind == 4)
      result = modern::submit(pool, [] { return std::make_unique<int>(42); })
        .then([&](const std::unique_ptr<int>& value) -> modern::task<int>
        {
          co_await modern::submit(pool, [&] { started.set(); release.wait(); });
          co_return *value;
        });
    else
      result = modern::submit(pool, []() -> int { throw std::runtime_error("parent"); })
        .catching([&](const std::exception_ptr& error) -> modern::task<int>
        {
          co_await modern::submit(pool, [&] { started.set(); release.wait(); });
          bool caught = false;
          try { std::rethrow_exception(error); }
          catch (const std::runtime_error&) { caught = true; }
          co_return caught ? 42 : 0;
        });
    // On one worker, the queued handler invocation has returned and its queue
    // callable has been destroyed before this blocked child can start.
    started.wait();
    release.set();
    require(result.get() == 42, "async composition lost its closure");
    pool.shutdown();
    pool.join();
  }
}

void test_environment(modern::thread_pool& pool)
{
  std::stop_source stop;
  modern::trace::TraceContext trace;
  trace.trace_id[0] = std::byte{0x42};

  modern::task_environment environment;
  environment.scheduler = pool.get_scheduler();
  environment.frame_resource = pool.resource();
  environment.trace_context = trace;
  environment.stop_token = stop.get_token();
  environment.execution_deadline = modern::deadline::after(5s);

  modern::task_environment_scope scope{environment};
  auto inspect = [&]() -> modern::task<bool>
  {
    auto current = co_await modern::this_task::environment();
    auto scheduler = co_await modern::this_task::scheduler();
    auto resource = co_await modern::this_task::memory_resource();
    auto inherited_trace = co_await modern::this_task::trace_context();
    auto token = co_await modern::this_task::stop_token();
    auto inherited_deadline = co_await modern::this_task::deadline();
    co_return scheduler.valid()
      && resource == pool.resource()
      && inherited_trace == trace
      && token.stop_possible()
      && inherited_deadline == environment.execution_deadline;
  };

  require(inspect().get(), "task environment was not inherited");
}

void test_deadline_merge_and_async_scope(modern::thread_pool& pool)
{
  auto later = modern::deadline::after(10s);
  auto sooner = modern::deadline::after(1s);
  modern::task_environment merged;
  merged.execution_deadline = later;
  modern::task_environment source;
  source.execution_deadline = sooner;
  modern::merge_environment(merged, source);
  require(merged.execution_deadline == sooner, "earlier child deadline did not win");

  std::stop_source parent_stop;
  modern::task_environment environment;
  environment.scheduler = pool.get_scheduler();
  environment.frame_resource = pool.resource();
  environment.stop_token = parent_stop.get_token();
  environment.execution_deadline = sooner;

  modern::task_environment_scope environment_scope{environment};
  modern::task_scope scope{pool.get_scheduler(), pool.resource()};
  std::atomic<bool> propagated = false;
  modern::sync::manual_reset_event resume_child;
  scope.spawn_async([&]() -> modern::task<void>
  {
    const auto token = co_await modern::this_task::stop_token();
    const auto child_deadline = co_await modern::this_task::deadline();
    co_await modern::submit(pool, [&] { resume_child.wait(); });
    propagated.store(
      token.stop_possible() && child_deadline == sooner,
      std::memory_order_release);
  });
  // The temporary coroutine closure has left its full expression before resume.
  resume_child.set();
  scope.join();
  require(propagated.load(std::memory_order_acquire),
    "async scope did not propagate its task environment");

  parent_stop.request_stop();
  require(scope.stop_requested(), "parent stop was not propagated into task scope");
}

void test_cancellation(modern::thread_pool& pool)
{
  std::stop_source source;
  source.request_stop();
  auto cancelled = modern::submit(pool, source.get_token(), [] { return 1; });

  bool observed = false;
  try
  {
    (void)cancelled.get();
  }
  catch (const modern::operation_cancelled&)
  {
    observed = true;
  }
  require(observed, "stopped task did not throw operation_cancelled");
}

void test_deadline_cancellation_controller(modern::thread_pool& pool)
{
  modern::scheduled_executor timers{pool};

  modern::deadline_cancellation_controller timed{
    timers, {}, modern::deadline::after(5ms)};
  for (int attempt = 0; attempt != 100 && !timed.token().stop_requested(); ++attempt)
    std::this_thread::sleep_for(1ms);
  require(timed.token().stop_requested(), "deadline did not request cancellation");
  require(timed.outcome() == modern::cancellation_outcome::deadline_expired,
    "deadline controller reported the wrong outcome");
  require(!timed.complete(), "completion won after the deadline had already completed");

  std::stop_source parent;
  modern::deadline_cancellation_controller cancelled{
    timers, parent.get_token(), modern::deadline::after(1s)};
  parent.request_stop();
  require(cancelled.token().stop_requested(), "parent stop did not request cancellation");
  require(cancelled.outcome() == modern::cancellation_outcome::parent_cancelled,
    "parent cancellation reported the wrong outcome");

  modern::deadline_cancellation_controller completed{
    timers, {}, modern::deadline::after(1s)};
  require(completed.complete(), "completion did not win a pending controller");
  require(!completed.token().stop_requested(), "normal completion requested stop");
  require(completed.outcome() == modern::cancellation_outcome::completed,
    "completion outcome was not retained");

  timers.shutdown();
  timers.join();
}

void test_move_only_and_races(modern::thread_pool& pool)
{
  auto pointer = modern::submit(pool, []
    {
      return std::make_unique<int>(42);
    })
    .then([](std::unique_ptr<int> value)
    {
      return *value;
    });
  require(pointer.get() == 42, "move-only result was not propagated");

  auto returned_pointer = modern::submit(pool, [] { return 42; })
    .then([](int value) { return std::make_unique<int>(value); })
    .get();
  require(returned_pointer && *returned_pointer == 42,
    "move-only continuation result was copied or lost");

  auto executor = modern::scheduler{std::make_shared<async_test_executor>()};
  constexpr int iterations = 64;
  std::atomic<int> completed = 0;
  std::vector<modern::task<void>> waiters;
  waiters.reserve(iterations);
  for (int i = 0; i < iterations; ++i)
    waiters.push_back(race_waiter(executor, completed));

  for (auto& waiter : waiters)
    waiter.get();

  require(completed.load(std::memory_order_relaxed) == iterations,
    "completion/await registration race lost a resume");
}
// Completion of a task must not become observable while frame locals are
// still being destroyed: observers woken by the completion (get(), chained
// continuations) may depend on resources the frame still owns.
class cleanup_probe
{
public:
  cleanup_probe(
    modern::sync::manual_reset_event* entered,
    std::atomic<bool>* cleanup_done,
    modern::sync::manual_reset_event* gate,
    modern::sync::manual_reset_event* cleanup_finished = nullptr)
    : entered_(entered), cleanup_done_(cleanup_done), gate_(gate),
      cleanup_finished_(cleanup_finished)
  {
  }

  ~cleanup_probe()
  {
    entered_->set();
    if (gate_)
      gate_->wait();
    cleanup_done_->store(true);
    // Signals only after cleanup_done_, so a waiter can safely read both.
    if (cleanup_finished_)
      cleanup_finished_->set();
  }

private:
  modern::sync::manual_reset_event* entered_;
  std::atomic<bool>* cleanup_done_;
  modern::sync::manual_reset_event* gate_;
  modern::sync::manual_reset_event* cleanup_finished_;
};

// Guarantees the blocking gates open while an assertion failure unwinds, so
// the completing worker can finish and the scoped pool can join.
struct event_releaser
{
  event_releaser(
    modern::sync::manual_reset_event* release,
    modern::sync::manual_reset_event* hold)
    : release_(release), hold_(hold)
  {
  }

  ~event_releaser()
  {
    release_->set();
    hold_->set();
  }

private:
  modern::sync::manual_reset_event* release_;
  modern::sync::manual_reset_event* hold_;
};

// The producer cannot complete until the calling test has returned from
// the eager coroutine constructor and explicitly releases it. Otherwise a
// ready co_await could run the blocking frame destructor on the test thread
// itself, preventing that thread from ever opening the cleanup gate.
// Coroutine parameters (including the result factory) live in the frame.
template<class Factory>
auto gated_cleanup_task(
    modern::thread_pool& pool,
    modern::sync::manual_reset_event& started,
    modern::sync::manual_reset_event& release,
    modern::sync::manual_reset_event& cleanup_entered,
    std::atomic<bool>& cleanup_done,
    modern::sync::manual_reset_event& hold,
    Factory make_result) -> modern::task<decltype(make_result())>
{
  cleanup_probe probe{&cleanup_entered, &cleanup_done, &hold};
  co_await modern::submit(pool, [&started, &release]
  {
    started.set();
    release.wait();
  });
  if constexpr (std::is_void_v<decltype(make_result())>)
  {
    make_result();
    co_return;
  }
  else
    co_return make_result();
}

int completion_case_failures = 0;

void run_case(const char* name, void (*fn)())
{
  std::fprintf(stderr, "CASE %s: START\n", name);
  try { fn(); std::printf("CASE %s: PASS\n", name); }
  catch (const std::exception& e)
  {
    ++completion_case_failures;
    std::printf("CASE %s: FAIL: %s\n", name, e.what());
  }
}

void case_a()
{
  // Case A: a value task must not report ready() while its frame-local
  // destructor is still running.
  modern::sync::manual_reset_event started, release, hold;
  modern::sync::manual_reset_event cleanup_entered;
  std::atomic<bool> cleanup_done{false};
  modern::thread_pool pool{1};
  event_releaser releaser{&release, &hold};
  auto subject = gated_cleanup_task(
    pool, started, release, cleanup_entered, cleanup_done, hold,
    [] { return 42; });
  require(started.wait_for(5s), "gated task never reached its suspension");
  release.set();
  require(cleanup_entered.wait_for(5s), "frame local destructor never ran");
  require(!subject.ready(),
    "completion became observable before frame cleanup finished");
  hold.set();
  require(subject.get() == 42, "task value was lost");
  require(cleanup_done.load(), "cleanup completion was never observed");
}

void case_b()
{
  // Case B: a continuation chained with then_on must observe cleanup as
  // finished when it runs. The second worker lets the chained continuation
  // run while the first worker is still blocked inside the frame destructor.
  modern::sync::manual_reset_event started, release, hold;
  modern::sync::manual_reset_event cleanup_entered;
  std::atomic<bool> cleanup_done{false};
  modern::thread_pool pool{2};
  event_releaser releaser{&release, &hold};
  auto parent = gated_cleanup_task(
    pool, started, release, cleanup_entered, cleanup_done, hold,
    [] { return 42; });
  require(started.wait_for(5s), "gated task never reached its suspension");
  release.set();
  require(cleanup_entered.wait_for(5s), "frame local destructor never ran");
  bool continuation_saw_cleanup = false;
  auto chained = std::move(parent).then_on(pool.get_scheduler(),
    [&cleanup_done, &continuation_saw_cleanup](int value)
    {
      continuation_saw_cleanup = cleanup_done.load();
      return value;
    });
  hold.set();
  require(chained.get() == 42, "chained task lost its value");
  require(continuation_saw_cleanup,
    "chained continuation ran before frame cleanup finished");
}

void case_c()
{
  // Case C: the same ordering guarantee holds for task<void>.
  modern::sync::manual_reset_event started, release, hold;
  modern::sync::manual_reset_event cleanup_entered;
  std::atomic<bool> cleanup_done{false};
  modern::thread_pool pool{1};
  event_releaser releaser{&release, &hold};
  auto subject = gated_cleanup_task(
    pool, started, release, cleanup_entered, cleanup_done, hold,
    [] {});
  require(started.wait_for(5s), "gated task never reached its suspension");
  release.set();
  require(cleanup_entered.wait_for(5s), "frame local destructor never ran");
  require(!subject.ready(),
    "completion became observable before frame cleanup finished");
  hold.set();
  subject.get();
  require(cleanup_done.load(), "cleanup completion was never observed");
}

void case_d()
{
  // Case D: move-only results keep the ordering guarantee.
  modern::sync::manual_reset_event started, release, hold;
  modern::sync::manual_reset_event cleanup_entered;
  std::atomic<bool> cleanup_done{false};
  modern::thread_pool pool{1};
  event_releaser releaser{&release, &hold};
  auto subject = gated_cleanup_task(
    pool, started, release, cleanup_entered, cleanup_done, hold,
    [] { return std::make_unique<int>(42); });
  require(started.wait_for(5s), "gated task never reached its suspension");
  release.set();
  require(cleanup_entered.wait_for(5s), "frame local destructor never ran");
  require(!subject.ready(),
    "completion became observable before frame cleanup finished");
  hold.set();
  auto value = subject.get();
  require(value && *value == 42, "move-only task value was lost");
  require(cleanup_done.load(), "cleanup completion was never observed");
}

void case_e()
{
  // Case E: an escaping exception still runs frame cleanup before the task
  // reports its failure, and the exception is preserved.
  modern::sync::manual_reset_event started, release;
  modern::sync::manual_reset_event cleanup_entered;
  std::atomic<bool> cleanup_done{false};
  modern::thread_pool pool{1};
  auto subject = [&]() -> modern::task<int>
  {
    cleanup_probe probe{&cleanup_entered, &cleanup_done, nullptr};
    co_await modern::submit(pool, [&started] { started.set(); });
    throw std::runtime_error("body failure");
  }();
  require(started.wait_for(5s), "gated task never reached its suspension");
  release.set();
  bool saw_exception = false;
  try
  {
    subject.get();
  }
  catch (const std::runtime_error& error)
  {
    saw_exception = std::string{error.what()} == "body failure";
  }
  require(saw_exception, "frame exception was not preserved");
  require(cleanup_done.load(), "cleanup completion was never observed");
}

void case_f()
{
  // Case F: a cancelled await unwinds the frame; cleanup runs and the
  // cancellation is preserved.
  modern::sync::manual_reset_event cleanup_entered;
  std::atomic<bool> cleanup_done{false};
  modern::thread_pool pool{1};
  std::stop_source source;
  source.request_stop();
  auto subject = [&]() -> modern::task<int>
  {
    cleanup_probe probe{&cleanup_entered, &cleanup_done, nullptr};
    co_await modern::submit(pool, source.get_token(), [] { return 1; });
    co_return 0;
  }();
  bool saw_cancellation = false;
  try
  {
    subject.get();
  }
  catch (const modern::operation_cancelled&)
  {
    saw_cancellation = true;
  }
  require(saw_cancellation, "cancellation was not preserved");
  require(cleanup_done.load(),
    "cancelled frame cleanup was never observed");
}

// A coroutine that never suspends must still run the full completion
// protocol: frame cleanup completes and the result is published before
// construction returns, so ready()/get() are immediately observable.
void case_g()
{
  modern::sync::manual_reset_event cleanup_entered;
  std::atomic<bool> cleanup_done{false};
  auto subject = [&cleanup_entered, &cleanup_done]() -> modern::task<int>
  {
    // No gate: a blocking probe would deadlock inside the eager constructor.
    cleanup_probe probe{&cleanup_entered, &cleanup_done, nullptr};
    co_return 42;
  }();
  require(cleanup_entered.is_set(),
    "immediate completion never entered frame cleanup");
  require(cleanup_done.load(),
    "immediate completion frame cleanup was never observed");
  require(subject.ready(), "immediate completion was not ready");
  require(subject.get() == 42, "immediate completion result changed");
}

// Detaching a suspended task must not cancel or leak the work: the producer
// finishes on its own, cleans its frame, and publishes the result even though
// no task object owns it any more.
void case_h()
{
  modern::sync::manual_reset_event started;
  modern::sync::manual_reset_event release;
  modern::sync::manual_reset_event cleanup_entered;
  modern::sync::manual_reset_event cleanup_finished;
  std::atomic<bool> cleanup_done{false};
  std::atomic<bool> body_done{false};
  modern::thread_pool pool{1};
  // Declared after the pool so the gate opens before the pool is joined.
  event_releaser releaser{&release, &release};

  auto gated = modern::submit(pool, [&started, &release]
  {
    started.set();
    release.wait();
    return 42;
  });
  // The coroutine body reads captures after its first suspension, so the
  // lambda object must outlive the frame: a temporary lambda's captures die
  // at the end of the declaration while the frame is still suspended.
  auto subject_lambda =
    [&gated, &cleanup_entered, &cleanup_done, &cleanup_finished, &body_done]()
    -> modern::task<int>
  {
    cleanup_probe probe{&cleanup_entered, &cleanup_done, nullptr,
      &cleanup_finished};
    auto value = co_await std::move(gated);
    body_done.store(true);
    co_return value;
  };
  auto subject = subject_lambda();

  require(started.wait_for(5s), "gated producer never started");
  subject.detach();
  require(!subject.valid(), "detached task still reports valid");
  require(!subject.ready(), "detached task still reports ready");
  release.set();
  // cleanup_finished is set after body_done and cleanup_done on the worker,
  // so reading them after the event wait is race-free.
  require(cleanup_finished.wait_for(5s),
    "detached producer never finished frame cleanup");
  require(body_done.load(), "detached producer body never completed");
  require(cleanup_done.load(),
    "detached producer frame cleanup was never observed");
}

// A scheduler that rejects work must not terminate or be silently retried:
// continuation dispatch falls back to inline execution once, and a rejection
// of the chained submit surfaces through the task's exception state.
void case_i()
{
  std::atomic<int> rejections{0};
  modern::scheduler rejecting{
    std::make_shared<rejecting_executor>(&rejections)};
  modern::thread_pool pool{1};

  // Subpath 1: dispatching the chained continuation through the rejecting
  // scheduler falls back to inline execution; the chained body's own submit
  // is rejected as well and the exception surfaces through get().
  {
    modern::sync::manual_reset_event started;
    modern::sync::manual_reset_event gate;
    event_releaser releaser{&gate, &gate};
    auto producer = modern::submit(pool, [&started, &gate]
    {
      started.set();
      gate.wait();
      return 7;
    });
    auto chained = std::move(producer).then_on(rejecting,
      [](int value) { return value + 1; });
    require(started.wait_for(5s), "gated producer never started");
    gate.set();
    bool saw_rejection = false;
    try
    {
      chained.get();
    }
    catch (const std::runtime_error& error)
    {
      saw_rejection =
        std::string(error.what()) == "scheduler rejected the operation";
    }
    require(saw_rejection,
      "chained scheduler rejection did not surface through get()");
    require(rejections.load() == 2,
      "expected exactly two rejections on the chained path");
  }

  // Subpath 2: awaiting a pending producer under a rejecting environment
  // still delivers the value through the inline fallback.
  {
    modern::sync::manual_reset_event started;
    modern::sync::manual_reset_event gate;
    event_releaser releaser{&gate, &gate};
    auto producer = modern::submit(pool, [&started, &gate]
    {
      started.set();
      gate.wait();
      return 43;
    });
    modern::task_environment environment;
    environment.scheduler = rejecting;
    modern::task_environment_scope scope{environment};
    // Only the eager body reads the capture; named defensively so the frame
    // never depends on temporary-lambda storage.
    auto consumer_lambda = [&producer]() -> modern::task<int>
    {
      auto value = co_await std::move(producer);
      co_return value;
    };
    auto consumer = consumer_lambda();
    require(started.wait_for(5s), "gated producer never started");
    gate.set();
    require(consumer.get() == 43,
      "awaited value was lost to scheduler rejection");
    require(rejections.load() == 3,
      "expected exactly three rejections across both paths");
  }
}

void test_completion_observable_after_frame_cleanup()
{
  run_case("A value ordering", case_a);
  run_case("B chained continuation ordering", case_b);
  run_case("C void ordering", case_c);
  run_case("D move-only ordering", case_d);
  run_case("E exception path", case_e);
  run_case("F cancellation path", case_f);
  run_case("G immediate completion", case_g);
  run_case("H detach", case_h);
  run_case("I rejected scheduler", case_i);
  require(completion_case_failures == 0,
    "completion-ordering regression cases failed");
}
} // namespace

int main()
{
  std::fprintf(stderr, "START small_submit_allocations\n");
  test_small_submit_allocations();
  std::fprintf(stderr, "START suspended_handler_lifetimes\n");
  test_suspended_handler_lifetimes();
  modern::thread_pool pool{4};
  std::fprintf(stderr, "START composition\n");
  test_composition(pool);
  std::fprintf(stderr, "START environment\n");
  test_environment(pool);
  std::fprintf(stderr, "START deadline_merge_and_async_scope\n");
  test_deadline_merge_and_async_scope(pool);
  std::fprintf(stderr, "START cancellation\n");
  test_cancellation(pool);
  std::fprintf(stderr, "START deadline_cancellation_controller\n");
  test_deadline_cancellation_controller(pool);
  std::fprintf(stderr, "START move_only_and_races\n");
  test_move_only_and_races(pool);
  std::fprintf(stderr, "START completion_observable_after_frame_cleanup\n");
  test_completion_observable_after_frame_cleanup();
  std::fprintf(stderr, "START pool shutdown/join\n");
  pool.shutdown();
  pool.join();
}
