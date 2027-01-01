// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <moq/moq.hpp>
#include "moq-guard.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

// The thread one output or source runs its moq continuations on, in order.
//
// Owning one per object keeps continuations off the moq-ffi runtime, lets a slow
// one (a video decode, an OBS signal the frontend handles inline) delay only its
// own object, and gives teardown a hard boundary: once Stop() returns from another
// thread, none of this object's continuations is running or will run.
class MoQWorker {
public:
	MoQWorker() : state(std::make_shared<State>()), thread([state = state] { Run(*state); }) {}

	~MoQWorker() { Stop(); }

	MoQWorker(const MoQWorker &) = delete;
	MoQWorker &operator=(const MoQWorker &) = delete;

	// The executor to hand Future::then. It refuses tasks once stopped, which drops them.
	moq::Executor Executor() const
	{
		return [state = state](moq::Task task) {
			return MoQGuard([&] {
				std::lock_guard<std::mutex> lock(state->mutex);
				if (!state->accepting || !task)
					return false;
				state->tasks.push_back(std::move(task));
				state->ready.notify_one();
				return true;
			});
		};
	}

	// A single replaceable alarm on the continuation thread, dropped once stopped. A
	// task already running may outlive cancellation, just like a completed continuation.
	void WakeAt(std::chrono::steady_clock::time_point when, moq::Task task)
	{
		// The replaced (or refused) task is `task`, so it is released after the lock.
		std::lock_guard<std::mutex> lock(state->mutex);
		if (!state->accepting)
			return;
		state->when = when;
		std::swap(state->alarm, task);
		state->ready.notify_one();
	}

	// Drops the queued tasks and the alarm, and waits out a running one. Called from a continuation it
	// cannot wait for itself, so it only stops accepting and lets the thread finish.
	void Stop()
	{
		std::deque<moq::Task> dropped;
		moq::Task alarm;
		{
			std::lock_guard<std::mutex> lock(state->mutex);
			state->accepting = false;
			dropped.swap(state->tasks);
			std::swap(alarm, state->alarm);
		}
		state->ready.notify_all();
		// Released outside the lock: a task's captures may own moq objects.
		dropped.clear();
		alarm = {};

		if (!thread.joinable())
			return;
		if (thread.get_id() == std::this_thread::get_id())
			thread.detach();
		else
			thread.join();
	}

private:
	struct State {
		std::mutex mutex;
		std::condition_variable ready;
		std::deque<moq::Task> tasks;
		std::chrono::steady_clock::time_point when;
		moq::Task alarm;
		bool accepting = true;
	};

	static void Run(State &state)
	{
		for (;;) {
			moq::Task task;
			{
				std::unique_lock<std::mutex> lock(state.mutex);
				for (;;) {
					if (!state.accepting)
						return;
					if (state.alarm && state.when <= std::chrono::steady_clock::now()) {
						task = std::exchange(state.alarm, {});
						break;
					}
					if (!state.tasks.empty()) {
						task = std::move(state.tasks.front());
						state.tasks.pop_front();
						break;
					}
					if (state.alarm) {
						const auto when = state.when;
						state.ready.wait_until(lock, when);
					} else {
						state.ready.wait(lock);
					}
				}
			}
			MoQGuard(task);
		}
	}

	// Shared with the thread and every executor copy, so a late post after the owner
	// is gone finds a closed queue instead of freed memory.
	std::shared_ptr<State> state;
	std::thread thread;
};
