// SPDX-License-Identifier: GPL-2.0-or-later
#include "moq-encoder-latency-test.h"
#include "moq-encoder-rate-test.h"
#include "moq-url-test.h"
#include "moq-token-refusal-test.h"

int main()
{
	TestEncoderLatency();
	TestEncoderRate();
	TestUrl();
	TestTokenRefusal();
}
