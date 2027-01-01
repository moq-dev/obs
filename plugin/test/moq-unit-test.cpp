// SPDX-License-Identifier: GPL-2.0-or-later
#include "moq-dock-state-test.h"
#include "moq-url-test.h"
#include "moq-token-refusal-test.h"

int main()
{
	moq_dock::TestDockState();
	TestUrl();
	TestTokenRefusal();
}
