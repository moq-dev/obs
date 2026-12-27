// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <utility>

// An answer may already be queued on the worker when another token replaces it.
class MoQTokenPresentation {
public:
	enum class State { Idle, Pending, Accepted, Refused };
	struct Status {
		State state = State::Idle;
		std::string reason;
	};

	uint64_t Present()
	{
		status = {State::Pending, {}};
		return ++generation;
	}

	bool Answer(uint64_t ticket, Status answer)
	{
		if (ticket != generation || status.state != State::Pending)
			return false;
		status = std::move(answer);
		return true;
	}

	// Show acceptance for one dock refresh. Pending and refused stay visible.
	Status Poll()
	{
		if (status.state == State::Accepted)
			return std::exchange(status, Status{});
		return status;
	}

	void Clear() { status = {}; }

private:
	uint64_t generation = 0;
	Status status;
};
