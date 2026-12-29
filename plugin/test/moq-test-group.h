// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdio>
#include <initializer_list>
#include <string_view>

struct TestGroup {
	const char *name;
	void (*run)();
};

// The same table drives standalone runs and unit.sh's process-per-group runs.
inline int RunTestGroups(int argc, char **argv, std::initializer_list<TestGroup> groups)
{
	if (argc == 2 && std::string_view(argv[1]) == "--list") {
		for (auto group : groups)
			std::puts(group.name);
		return 0;
	}

	bool ran = false;
	for (auto group : groups) {
		if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == group.name)) {
			group.run();
			ran = true;
		}
	}
	if (!ran) {
		std::fprintf(stderr, "usage: %s [--list|group]\n", argv[0]);
		return 2;
	}
	return 0;
}
