// SPDX-License-Identifier: GPL-2.0-or-later
#include "moq-dial.h"
#include "moq-url.h"

#include <cassert>
#include <cstdio>

int main()
{
	for (const char *scheme : {"http", "ws", "tcp", "TCP", "Http", "Ws"})
		assert(MoQDial::IsCleartext(scheme));
	for (const char *scheme : {"https", "wss", "moqt", "moql", "HTTPS"})
		assert(!MoQDial::IsCleartext(scheme));
	assert(MoQQueryValue("https://relay/?%6a%77t=expired", "jwt") == "expired");
	assert(MoQQueryValue("/?jwt=", "jwt").has_value());
	assert(MoQQueryValue("/?jwt", "jwt").has_value());
	assert(!MoQQueryValue("/?other=jwt%3Dfoo", "jwt"));
	assert(MoQQueryValue("/?a=b#c&jwt=embedded", "jwt") == "embedded");
	auto check = [](std::string url, const char *clean, const char *expected) {
		std::string token;
		assert(MoQPeelJwt(url, token));
		assert(url == clean && token == expected);
		assert(!MoQQueryValue(url.substr(0, url.find('#')), "jwt"));
	};
	check("https://r/live?a=%2f+&%6a%77t=hello%2Bthere&b=2#frag", "https://r/live?a=%2f+&b=2#frag", "hello+there");
	check("https://r/live?jwt=first&a=1", "https://r/live?a=1", "first");
	check("https://r/live?jwt=&a=1", "https://r/live?a=1", "");
	check("https://r/live?jwt=old#frag", "https://r/live#frag", "old");
	check("https://r/live#frag?jwt=ignored", "https://r/live#frag?jwt=ignored", "");
	check("unix://socket?path=%2Flive%3Fkeep%3Dyes%26jwt%3Dsecret&x=1",
	      "unix://socket?path=%2Flive%3Fkeep%3Dyes&x=1", "secret");
	check("UNIX:///tmp/s?path=%2F%3Fjwt%3Dold", "UNIX:///tmp/s?path=%2F", "old");
	for (std::string bad : {"?jwt=one&jwt=two", "?jwt=%00secret", "unix:/s?path=%3Fjwt%3Da%26jwt%3Db"}) {
		std::string token;
		assert(!MoQPeelJwt(bad, token));
		assert(token.empty());
	}
	std::puts("publish tokens reject cleartext network schemes: ok");
}
