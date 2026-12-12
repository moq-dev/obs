// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <string>

// The relay's refusal of the token presented last, if any. Each presented token
// gets a ticket, and an answer for an older one is stale: it may already be queued
// on the worker when the next token is presented.
class MoQTokenRefusal {
public:
	// Starts waiting on a newly presented token, clearing any earlier refusal, and
	// returns the ticket its answer carries.
	uint64_t Present()
	{
		reason.clear();
		return ++generation;
	}

	// Records the refusal unless a later token replaced `ticket`'s, returning whether it did.
	bool Refuse(uint64_t ticket, std::string refusal)
	{
		if (ticket != generation)
			return false;
		reason = std::move(refusal);
		return true;
	}

	// Forgets the refusal and turns every outstanding ticket stale.
	void Clear()
	{
		reason.clear();
		++generation;
	}

	// Empty unless the relay refused the token presented last.
	const std::string &Reason() const { return reason; }

private:
	uint64_t generation = 0;
	std::string reason;
};
