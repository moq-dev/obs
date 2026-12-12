// SPDX-License-Identifier: GPL-2.0-or-later
//
// The relay's answer to a replaced token can already be queued on the worker when
// the next one is presented, so only the answer to the token presented last counts.

#include "moq-token-refusal.h"

#include <cstdio>

#define CHECK(cond)                                                                         \
	do {                                                                                \
		if (!(cond)) {                                                              \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			return 1;                                                           \
		}                                                                           \
	} while (0)

int main()
{
	{
		MoQTokenRefusal refusal;
		const uint64_t stale = refusal.Present();
		const uint64_t current = refusal.Present();
		CHECK(!refusal.Refuse(stale, "expired"));
		CHECK(refusal.Reason().empty());
		CHECK(refusal.Refuse(current, "forbidden"));
		CHECK(refusal.Reason() == "forbidden");
	}
	printf("a replaced token's answer is ignored: ok\n");

	{
		MoQTokenRefusal refusal;
		refusal.Refuse(refusal.Present(), "forbidden");
		CHECK(refusal.Reason() == "forbidden");
		refusal.Present();
		CHECK(refusal.Reason().empty());
	}
	printf("a new token clears the refusal: ok\n");

	{
		MoQTokenRefusal refusal;
		const uint64_t ticket = refusal.Present();
		refusal.Clear();
		refusal.Refuse(ticket, "forbidden");
		CHECK(refusal.Reason().empty());
	}
	printf("a reset turns outstanding answers stale: ok\n");
	return 0;
}
