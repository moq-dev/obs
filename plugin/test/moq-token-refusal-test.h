// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "moq-token-refusal.h"

#include <cassert>
#include <cstdio>

static void TestTokenRefusal()
{
	using State = MoQTokenPresentation::State;
	MoQTokenPresentation token;
	for (auto answer : {State::Accepted, State::Refused}) {
		const auto old = token.Present();
		const auto current = token.Present();
		assert(!token.Answer(old, {answer, "stale"}));
		assert(token.Poll().state == State::Pending);
		assert(token.Answer(current, {answer, answer == State::Refused ? "expired" : ""}));
		assert(token.Poll().state == answer);
		if (answer == State::Refused)
			assert(token.Poll().reason == "expired");
		else
			assert(token.Poll().state == State::Idle);
		const auto next = token.Present();
		assert(token.Poll().reason.empty());
		token.Clear();
		assert(!token.Answer(next, {answer, "late"}));
		assert(token.Poll().state == State::Idle);
	}
	std::puts("only the latest relay answer updates token status: ok");
}
