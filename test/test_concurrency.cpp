#include <gtest/gtest.h>
#include <khook.hpp>
#include "helpers.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <thread>
#include <vector>

namespace {

using TargetFn = int (*)(int);

constexpr std::size_t PAGE_BYTES = 4096;
constexpr int SLOT_COUNT = 300;

std::atomic<int> g_original_calls[2];

// A separate counter per index keeps the linker from folding the functions
template<int INDEX>
NOINLINE int Target(int value) {
	++g_original_calls[INDEX];
	return value + 1;
}

// The library leaves a hooked vtable page read-only, so nothing else may live on it
struct alignas(PAGE_BYTES) FakeVtable {
	void* slots[PAGE_BYTES / sizeof(void*)];

	FakeVtable() {
		for (auto& slot : slots) {
			slot = reinterpret_cast<void*>(&Target<1>);
		}
	}
};
static_assert(sizeof(FakeVtable) == PAGE_BYTES);
FakeVtable g_vtable;

struct HookContext {
	std::atomic<int> pre_calls{0};
	std::atomic<int> post_calls{0};
	std::atomic<bool> retired{false};
	std::atomic<bool> called_after_removal{false};
};

}

class ConcurrencyTests : public ::testing::Test {
protected:
	static int HookPre(int) {
		auto context = KHook::GetContext<HookContext>();
		++context->pre_calls;
		if (context->retired) {
			context->called_after_removal = true;
		}
		KHook::SaveReturnValue(KHook::Action::Ignore, nullptr, 0, nullptr, nullptr, false);
		return 0;
	}

	static int HookPost(int) {
		++KHook::GetContext<HookContext>()->post_calls;
		KHook::SaveReturnValue(KHook::Action::Ignore, nullptr, 0, nullptr, nullptr, false);
		return 0;
	}

	static int HookCallOriginal(int value) {
		int result = reinterpret_cast<TargetFn>(KHook::GetOriginalFunction())(value);
		KHook::SaveReturnValue(KHook::Action::Ignore, &result, sizeof(int), (void*)KHook::init_operator<int>, (void*)KHook::deinit_operator<int>, true);
		return result;
	}

	static int HookMakeReturn(int) {
		int result = *reinterpret_cast<int*>(KHook::GetCurrentValuePtr(true));
		KHook::DestroyReturnValue();
		return result;
	}

	static KHook::HookID_t HookFunction(TargetFn target, HookContext* context) {
		return KHook::SetupHook((void*)target, context, nullptr, (void*)&HookPre, (void*)&HookPost, (void*)&HookMakeReturn, (void*)&HookCallOriginal, 0x20, false);
	}

	static KHook::HookID_t HookSlot(int slot, HookContext* context) {
		return KHook::SetupVirtualHook(g_vtable.slots, slot, context, nullptr, (void*)&HookPre, (void*)&HookPost, (void*)&HookMakeReturn, (void*)&HookCallOriginal, 0x20, false);
	}

	// The volatile pointer keeps the compiler from assuming what the target returns
	static int Call(void* target, int value) {
		void* volatile address = target;
		return reinterpret_cast<TargetFn>(address)(value);
	}

	// Blocked threads cannot be recovered, so leave the process
	template<typename Body>
	static void RunOrAbandon(Body body) {
		auto task = std::async(std::launch::async, body);
		if (task.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
			ADD_FAILURE() << "Deadlock";
			std::fflush(stdout);
			std::_Exit(EXIT_FAILURE);
		}
		task.get();
	}

	template<typename Condition>
	static bool WaitFor(Condition condition) {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!condition()) {
			if (std::chrono::steady_clock::now() > deadline) {
				return false;
			}
			std::this_thread::yield();
		}
		return true;
	}
};

TEST_F(ConcurrencyTests, ConcurrentFirstHooksOnSameSlot) {
	static constexpr int THREADS = 4;
	static HookContext contexts[SLOT_COUNT][THREADS];
	static KHook::HookID_t ids[SLOT_COUNT][THREADS];

	RunOrAbandon([] {
		std::atomic<int> arrived{0};
		std::vector<std::thread> threads;
		for (int thread = 0; thread < THREADS; thread++) {
			threads.emplace_back([&arrived, thread] {
				for (int slot = 0; slot < SLOT_COUNT; slot++) {
					// Release all threads together on every slot
					++arrived;
					while (arrived < (slot + 1) * THREADS) {
						std::this_thread::yield();
					}
					ids[slot][thread] = HookSlot(slot, &contexts[slot][thread]);
				}
			});
		}
		for (auto& thread : threads) {
			thread.join();
		}
	});

	// A failed check can mean freed detours, so stop without touching any hook
	for (int slot = 0; slot < SLOT_COUNT; slot++) {
		for (auto id : ids[slot]) {
			ASSERT_NE(id, KHook::INVALID_HOOK) << "slot " << slot;
		}
		ASSERT_EQ(KHook::FindOriginalVirtual(g_vtable.slots, slot), (void*)&Target<1>) << "slot " << slot;
	}

	for (int slot = 0; slot < SLOT_COUNT; slot++) {
		// The worker inserts contended hooks later, so wait until one call runs all of them
		ASSERT_TRUE(WaitFor([slot] {
			for (auto& context : contexts[slot]) {
				context.pre_calls = context.post_calls = 0;
			}
			g_original_calls[1] = 0;
			if (Call(g_vtable.slots[slot], slot) != slot + 1 || g_original_calls[1] != 1) {
				return false;
			}
			for (auto& context : contexts[slot]) {
				if (context.pre_calls != 1 || context.post_calls != 1) {
					return false;
				}
			}
			return true;
		})) << "slot " << slot;
	}

	for (auto& slot_ids : ids) {
		for (auto id : slot_ids) {
			KHook::RemoveHook(id, false);
		}
	}
}

TEST_F(ConcurrencyTests, HookUnhookAndCallSameFunction) {
	static constexpr int THREADS = 2;
	static constexpr int ROUNDS = 20;
	// Never freed, a failed test can leave hooks that still use the contexts
	auto base = new HookContext;
	auto contexts = new HookContext[THREADS * ROUNDS];
	std::atomic<int> wrong_results{0};
	std::atomic<int> invalid_ids{0};
	std::atomic<int> missed_hooks{0};

	g_original_calls[0] = 0;
	// The target is hooked before the threads start, so they never race on a first hook
	auto base_id = HookFunction(&Target<0>, base);
	ASSERT_NE(base_id, KHook::INVALID_HOOK);

	RunOrAbandon([&] {
		std::atomic<bool> stop{false};
		std::vector<std::thread> callers;
		std::vector<std::thread> hookers;
		for (int thread = 0; thread < THREADS; thread++) {
			callers.emplace_back([&] {
				for (int value = 0; !stop; value++) {
					if (Call((void*)&Target<0>, value) != value + 1) {
						++wrong_results;
					}
					std::this_thread::yield();
				}
			});
			hookers.emplace_back([&, thread] {
				for (int round = 0; round < ROUNDS; round++) {
					auto& context = contexts[thread * ROUNDS + round];
					auto id = HookFunction(&Target<0>, &context);
					if (id == KHook::INVALID_HOOK) {
						++invalid_ids;
						continue;
					}
					// Every other hook is removed at once, often while it is still queued
					if (round % 2 == 0 && !WaitFor([&] { return context.pre_calls > 0; })) {
						++missed_hooks;
					}
					KHook::RemoveHook(id, false);
					context.retired = true;
				}
			});
		}
		for (auto& thread : hookers) {
			thread.join();
		}
		stop = true;
		for (auto& thread : callers) {
			thread.join();
		}
	});

	EXPECT_EQ(wrong_results, 0);
	EXPECT_EQ(invalid_ids, 0);
	EXPECT_EQ(missed_hooks, 0);
	EXPECT_EQ(base->pre_calls, g_original_calls[0]);
	for (int i = 0; i < THREADS * ROUNDS; i++) {
		EXPECT_EQ(contexts[i].pre_calls, contexts[i].post_calls) << "hook " << i;
		EXPECT_FALSE(contexts[i].called_after_removal) << "hook " << i;
	}

	KHook::RemoveHook(base_id, false);
}
