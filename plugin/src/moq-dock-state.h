// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <vector>

namespace moq_dock {

// Confirming spans the modal event loop. Activating spans the synchronous
// frontend start call until OBS signals preparation or starts the output.
enum class Phase {
	Loading,
	Idle,
	Confirming,
	Activating,
	Preparing,
	Starting,
	Live,
	Stopping,
	StopRequested,
	ForeignStarting,
	ForeignActive,
	ChangingProfile,
	Exited,
};

enum class Startup { None, Pending, Committed, Restoring };

struct State {
	Phase phase = Phase::Loading;
	Startup startup = Startup::None;

	bool Running() const
	{
		return phase == Phase::Starting || phase == Phase::Live || phase == Phase::Stopping ||
		       phase == Phase::StopRequested;
	}
	bool Foreign() const { return phase == Phase::ForeignStarting || phase == Phase::ForeignActive; }
	bool Polling() const { return Running() || Foreign(); }
};

struct Event {
	enum Kind {
		FinishedLoading,
		DraftEdited,
		StartRequested,
		StartConfirmCancelled,
		ServiceActivated,
		ServiceRefused,
		ServiceReplaced,
		StartReturned,
		ServiceRestored,
		StreamingPreparing,
		StreamingStarting,
		StreamingStarted,
		StreamingStopping,
		StreamingStopped,
		QtStreamingStopped,
		PollTick,
		StopRequested,
		ProfileChanging,
		ProfileChanged,
		Exit,
	} kind;
	bool active = false;
	bool isMoq = false;
	bool connected = false;
	bool hasFailure = false;
	bool withDelay = false;
};

enum class Action {
	StartStream,
	ActivateService,
	StopStream,
	SaveDraft,
	PersistDraft,
	ShowLiveFields,
	RestoreDraft,
	SetRunningUi,
	CommitStartupService,
	RestoreStartupService,
	DiscardStartupService,
	StartPoll,
	StopPoll,
	Refresh,
	ShowForeign,
	ShowConnecting,
	ShowStats,
	ShowStopping,
	ShowDisconnected,
	ShowError,
	ShowRefusal,
	Unregister,
};

struct Transition {
	State next;
	std::vector<Action> actions;
};

inline Transition Reduce(State state, Event event)
{
	using A = Action;
	using P = Phase;
	using S = Startup;
	const auto phase = state.phase;
	const auto startup = state.startup;
	const bool pending = startup == S::Pending;
	const Transition unchanged{state, {}};

	// Every exit from a pending swap consumes its snapshot exactly once.
	// Change state and fields before invoking OBS, which can call us back.
	auto move = [&](State next, std::initializer_list<A> effects = {}) {
		Transition result{next, {}};
		auto &actions = result.actions;
		if (!state.Running() && next.Running()) {
			actions.push_back(A::SaveDraft);
			actions.push_back(A::ShowLiveFields);
		} else if (state.Running() && !next.Running()) {
			actions.push_back(A::RestoreDraft);
		}
		if (phase != next.phase)
			actions.push_back(A::SetRunningUi);
		if (state.Polling() != next.Polling())
			actions.push_back(next.Polling() ? A::StartPoll : A::StopPoll);
		if (pending && next.startup != S::Pending && next.startup != S::Restoring) {
			if (next.startup == S::Committed)
				actions.push_back(A::CommitStartupService);
			else
				actions.push_back(A::DiscardStartupService);
		}
		actions.insert(actions.end(), effects);
		if (pending && next.startup == S::Restoring)
			actions.push_back(A::RestoreStartupService);
		return result;
	};

	if (phase == P::Exited)
		return unchanged;
	if (event.kind == Event::Exit)
		return move({P::Exited}, {A::Unregister});
	if (phase == P::Loading)
		return event.kind == Event::FinishedLoading ? move({P::Idle}, {A::Refresh}) : unchanged;
	if (event.kind == Event::ProfileChanging)
		return move({P::ChangingProfile}, {A::ShowDisconnected});
	if (event.kind == Event::ProfileChanged)
		return move({P::Idle}, {A::Refresh});
	if (phase == P::ChangingProfile)
		return unchanged;
	if (startup == S::Restoring)
		return event.kind == Event::ServiceRestored ? move({P::Idle}) : unchanged;

	const State stopped = pending ? State{P::Preparing, S::Restoring} : State{P::Idle};
	switch (event.kind) {
	case Event::DraftEdited:
		if (phase == P::Idle || phase == P::Confirming)
			return move(state, {A::SaveDraft, A::PersistDraft});
		break;
	case Event::StartRequested:
		if (phase == P::Idle)
			return move({P::Confirming}, {A::StartStream});
		break;
	case Event::StartConfirmCancelled:
		if (phase == P::Confirming)
			return move({P::Idle});
		break;
	case Event::ServiceActivated:
		if (phase == P::Confirming)
			return move({P::Activating, S::Pending}, {A::SaveDraft, A::ActivateService});
		break;
	case Event::ServiceRefused:
		if (pending)
			return move(stopped, {A::ShowRefusal});
		break;
	case Event::ServiceReplaced:
		// Losing ownership of the service doesn't cancel an OBS start.
		if (pending && phase == P::Activating)
			return move({P::Idle}, {A::Refresh});
		if (pending)
			return move({phase});
		break;
	case Event::StartReturned:
		// No PREPARING or STARTING means the broadcast dialog was cancelled.
		if (phase == P::Activating)
			return move(stopped, {A::ShowError});
		break;
	case Event::StreamingPreparing:
		if (!state.Polling())
			return move({P::Preparing, startup});
		break;
	case Event::StreamingStarting:
		// Advanced mode may attach the service only after STARTING.
		if (!event.isMoq)
			return move({P::ForeignStarting}, {A::ShowForeign});
		return move({P::Starting, startup}, {A::ShowConnecting});
	case Event::StreamingStarted:
		if (!event.isMoq)
			return move({P::ForeignActive}, {A::ShowForeign});
		if (phase == P::Stopping || phase == P::StopRequested)
			break;
		return move({P::Live, pending ? S::Committed : startup}, {A::Refresh});
	case Event::StopRequested:
		// STARTING alone cannot authorize a stop, even during Stream Delay.
		if (phase == P::Live && event.active && event.isMoq)
			return move({P::StopRequested, startup}, {A::StopStream});
		break;
	case Event::StreamingStopping:
		if (state.Running())
			return move({phase == P::StopRequested ? phase : P::Stopping, startup}, {A::ShowStopping});
		break;
	case Event::QtStreamingStopped:
		// DisplayStreamStartError can omit the frontend STOPPED event.
		if (event.withDelay || (!pending && phase != P::Preparing && phase != P::Starting &&
					phase != P::ForeignStarting && (event.active || !state.Polling())))
			break;
		[[fallthrough]];
	case Event::StreamingStopped:
		if (pending || phase == P::Starting ||
		    (state.Running() && phase != P::StopRequested && event.hasFailure))
			return move(stopped, {A::ShowError});
		if (state.Foreign() || (!state.Running() && event.active))
			return move({P::Idle}, {A::Refresh});
		if (state.Running() || phase == P::Preparing || phase == P::Confirming)
			return move({P::Idle}, {A::ShowDisconnected});
		break;
	case Event::PollTick:
		// Neither a connecting RTMP output nor a deferred MoQ dial needs
		// to be active yet. Only lifecycle callbacks release these guards.
		if (phase == P::ForeignStarting || phase == P::Preparing || phase == P::Activating)
			break;
		if (event.active && !event.isMoq)
			return move({P::ForeignActive}, {A::ShowForeign});
		if (phase == P::Starting)
			return move(state, {A::ShowConnecting});
		if (phase == P::Stopping || phase == P::StopRequested) {
			if (event.active || pending)
				break;
		}
		if (event.active && event.isMoq)
			return move({P::Live, startup}, {event.connected ? A::ShowStats : A::ShowConnecting});
		if (phase != P::Confirming) {
			const bool failed = event.hasFailure && phase != P::StopRequested;
			return move({P::Idle}, {failed ? A::ShowError : A::ShowDisconnected});
		}
		break;
	default:
		break;
	}
	return unchanged;
}

} // namespace moq_dock
