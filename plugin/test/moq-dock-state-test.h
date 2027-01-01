// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "moq-dock-state.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <queue>
#include <set>
#include <utility>

namespace moq_dock {

// Include stale callbacks as well as normal OBS sequences. Enumerate every
// observation, even those a particular output may never report together.
inline std::vector<Event> DockEvents()
{
	std::vector<Event> events;
	for (int i = Event::FinishedLoading; i <= Event::Exit; ++i) {
		const auto kind = static_cast<Event::Kind>(i);
		switch (kind) {
		case Event::PollTick:
		case Event::StreamingStopped:
		case Event::QtStreamingStopped:
		case Event::StopRequested:
			for (bool active : {false, true})
				for (bool moq : {false, true})
					for (bool connected : {false, true})
						for (bool failure : {false, true})
							events.push_back({kind, active, moq, connected, failure});
			if (kind == Event::QtStreamingStopped)
				events.push_back({kind, false, false, false, false, true});
			break;
		case Event::StreamingStarting:
		case Event::StreamingStarted:
			events.push_back({kind});
			events.push_back({kind, false, true});
			break;
		default:
			events.push_back({kind});
		}
	}
	return events;
}

inline bool LiveFields(Phase phase)
{
	return phase == Phase::Starting || phase == Phase::Live || phase == Phase::Stopping ||
	       phase == Phase::StopRequested;
}

inline bool NeedsTimer(Phase phase)
{
	return LiveFields(phase) || phase == Phase::ForeignStarting || phase == Phase::ForeignActive;
}

// Replay the effects as a widget, timer and single-use settings snapshot.
// Their values at each node are inductive invariants, so the BFS key only
// needs the reducer state. Check edges even when the target was visited.
inline State CheckDockEdge(State before, Event event)
{
	using A = Action;
	using P = Phase;
	using S = Startup;
	const auto result = Reduce(before, event);
	const auto after = result.next;
	const auto &actions = result.actions;
	auto has = [&](A action) {
		return std::find(actions.begin(), actions.end(), action) != actions.end();
	};
	bool snapshot = before.startup == S::Pending;
	bool redacted = LiveFields(before.phase);
	bool polling = NeedsTimer(before.phase);
	bool saved = false;
	for (auto action : actions) {
		switch (action) {
		case A::SaveDraft:
			assert(!redacted);
			saved = true;
			break;
		case A::PersistDraft:
			assert(saved && !redacted);
			break;
		case A::ShowLiveFields:
			assert(saved && !redacted);
			redacted = true;
			break;
		case A::RestoreDraft:
			assert(redacted);
			redacted = false;
			break;
		case A::ActivateService:
			assert(!snapshot && saved && !redacted);
			snapshot = true;
			break;
		case A::CommitStartupService:
		case A::RestoreStartupService:
		case A::DiscardStartupService:
			assert(snapshot);
			snapshot = false;
			break;
		case A::StartPoll:
			assert(!polling);
			polling = true;
			break;
		case A::StopPoll:
			assert(polling);
			polling = false;
			break;
		default:
			break;
		}
	}
	assert(snapshot == (after.startup == S::Pending));
	assert(!snapshot || after.phase == P::Activating || after.phase == P::Preparing || after.phase == P::Starting ||
	       after.phase == P::Stopping);
	assert(redacted == LiveFields(after.phase));
	assert(polling == NeedsTimer(after.phase));
	assert(has(A::SetRunningUi) == (before.phase != after.phase));
	assert(has(A::StartStream) == (event.kind == Event::StartRequested && before.phase == P::Idle));
	assert(has(A::ActivateService) == (event.kind == Event::ServiceActivated && before.phase == P::Confirming));
	assert(has(A::StopStream) ==
	       (event.kind == Event::StopRequested && before.phase == P::Live && event.active && event.isMoq));
	if (has(A::CommitStartupService))
		assert(event.kind == Event::StreamingStarted && event.isMoq && after.phase == P::Live &&
		       after.startup == S::Committed);
	if (has(A::RestoreStartupService))
		assert(after.startup == S::Restoring && actions.back() == A::RestoreStartupService);
	if (before.phase == P::Exited || (event.kind == Event::QtStreamingStopped && event.withDelay))
		assert(actions.empty() && before.phase == after.phase && before.startup == after.startup);
	if (event.kind == Event::Exit)
		assert(after.phase == P::Exited && after.startup == S::None);
	if (event.kind == Event::ServiceReplaced &&
	    (before.phase == P::Preparing || before.phase == P::Starting || before.phase == P::Stopping))
		assert(after.phase == before.phase);
	if (before.startup == S::Pending) {
		if (event.kind == Event::ProfileChanging || event.kind == Event::ProfileChanged ||
		    event.kind == Event::Exit || event.kind == Event::ServiceReplaced ||
		    (event.kind == Event::StreamingStarting && !event.isMoq))
			assert(has(A::DiscardStartupService));
		if (event.kind == Event::ServiceRefused || event.kind == Event::StreamingStopped ||
		    (event.kind == Event::QtStreamingStopped && !event.withDelay))
			assert(has(A::RestoreStartupService));
	}
	if (before.phase == P::Starting && event.kind == Event::PollTick && (!event.active || event.isMoq))
		assert(after.phase == P::Starting && has(A::ShowConnecting) && after.startup == before.startup);
	if (before.phase == P::ForeignStarting && event.kind == Event::PollTick)
		assert(after.phase == P::ForeignStarting);
	return after;
}

inline void TestDockState()
{
	const auto events = DockEvents();
	std::set<std::pair<Phase, Startup>> visited;
	std::queue<State> queue;
	auto visit = [&](State state) {
		if (visited.emplace(state.phase, state.startup).second)
			queue.push(state);
	};
	visit({});
	while (!queue.empty()) {
		auto state = queue.front();
		queue.pop();
		for (auto event : events)
			visit(CheckDockEdge(state, event));
	}
	// A disconnected subgraph must not turn the checks above into vacuous successes.
	for (auto phase :
	     {Phase::Idle, Phase::Confirming, Phase::Starting, Phase::Live, Phase::Stopping, Phase::StopRequested,
	      Phase::ForeignStarting, Phase::ForeignActive, Phase::ChangingProfile, Phase::Exited})
		assert(visited.count({phase, Startup::None}));
	for (auto phase : {Phase::Activating, Phase::Preparing, Phase::Starting, Phase::Stopping})
		assert(visited.count({phase, Startup::Pending}));
	assert(visited.count({Phase::Preparing, Startup::Restoring}));
	assert(visited.count({Phase::Live, Startup::Committed}));
	std::printf("dock lifecycle: %zu states, %zu transitions checked\n", visited.size(),
		    visited.size() * events.size());
}

} // namespace moq_dock
