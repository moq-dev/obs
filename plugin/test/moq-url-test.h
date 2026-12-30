// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "moq-url.h"

#include <cassert>
#include <cstdio>

static void TestUrl()
{
	assert(MoQDialScheme("HTTPS://relay") == "https");
	assert(MoQDialScheme(" \t\nWs://relay") == "ws");
	assert(MoQDialScheme("moqt://relay") == "moqt");
	for (const char *url : {"", " ", "relay", "://relay", "not a url"}) {
		assert(MoQDialScheme(url).empty());
		for (const char *token : {"", "secret"})
			assert(MoQValidateRelayUrl(url, token) == "A valid relay URL is required");
	}
	for (std::string scheme : {"http", "ws", "tcp", "TCP", "Http", " http"}) {
		assert(MoQIsCleartextScheme(MoQDialScheme(scheme + "://relay")));
		assert(MoQValidateRelayUrl(scheme + "://relay/?jwt=old", "") ==
		       "Bearer token requires a secure relay URL");
		assert(MoQValidateRelayUrl(scheme + "://relay", "secret") ==
		       "Bearer token requires a secure relay URL");
	}
	for (const char *url : {"http://user:pass@relay", "ws://user@relay", "tcp://user:pass@relay:4443",
				"http:/user:pass@relay", "http:\\user:pass@relay"})
		assert(MoQValidateRelayUrl(url, "") == "Cleartext relay URL must not contain userinfo");
	for (std::string scheme : {"https", "wss", "moqt", "moql", "tls", "unix", "HTTPS", " https"}) {
		assert(!MoQIsCleartextScheme(MoQDialScheme(scheme + "://relay")));
		assert(MoQValidateRelayUrl(scheme + "://relay", "").empty());
		assert(MoQValidateRelayUrl(scheme + "://relay", "secret").empty());
	}
	// Anything the client cannot dial is refused, even when its URL parser would repair it.
	for (const char *url : {"quic://relay", "rtmp://relay", "localhost:4443", "ht\ntp://relay", "http ://relay"})
		for (const char *token : {"", "secret"})
			assert(MoQValidateRelayUrl(url, token) == "Unsupported relay URL scheme");
	for (const char *url : {"https://relay/?jwt=", "https://relay/?a=1&%6awt=old#frag",
				"unix:///relay?path=%2F%3Fjwt%3Dold", "UNIX:///relay?path=%2F%3Fa%3Db%23c%26jwt%3D"}) {
		assert(MoQValidateRelayUrl(url, "").empty());
		assert(MoQValidateRelayUrl(url, "secret") ==
		       "Remove the URL's jwt parameter before setting a bearer token");
	}
	// Only the credential the client would read counts.
	for (const char *url :
	     {"https://relay/#?jwt=old", "https://relay/?path=%2F%3Fjwt%3Dold", "unix:///relay?jwt=old&path=%2Flive"})
		assert(MoQValidateRelayUrl(url, "secret").empty());
	for (const char *url :
	     {"https://relay/?jwt=one&jwt=two", "https://relay/?jwt=%00secret", "https://relay/?j%0Awt=one",
	      "unix:///relay?path=%2F%3Fjwt%3Done%26jwt%3Dtwo", "unix:///relay?path=%2F%3Fjwt%3D%00secret"}) {
		assert(MoQValidateRelayUrl(url, "").find("invalid or duplicate") != std::string::npos);
		assert(MoQValidateRelayUrl(url, "secret").find("invalid or duplicate") != std::string::npos);
	}
	assert(MoQValidateRelayUrl("https://relay/?note%0A=1", "").empty());

	assert(MoQNormalizeTlsOrigin("HTTPS://Relay:443").value_or("") == "https://relay");
	assert(MoQNormalizeTlsOrigin("wss://[2001:DB8::1]:443").value_or("") == "wss://[2001:db8::1]");
	assert(MoQNormalizeTlsOrigin("moqt://Relay:4443").value_or("") == "moqt://relay:4443");
	assert(MoQNormalizeTlsOrigin("tls://Relay:443").value_or("") == "tls://relay:443");
	for (const char *origin :
	     {"http://relay", "https://", "https://relay/path", "https://user@relay", "https://*.example",
	      "https://relay:0", "https://relay:65536", "tls://relay", "https://relay:bad", "https://relay?jwt=old",
	      "https://[relay]", "https://[:::]", "https://relay\\evil"})
		assert(!MoQNormalizeTlsOrigin(origin));
	assert(MoQExtractTlsOrigin("https://user:pass@Relay:443/live?jwt=old").value_or("") == "https://relay");
	assert(!MoQExtractTlsOrigin("https://evil.example\\@relay/live"));
	assert(!MoQExtractTlsOrigin("https:prod.example/x://dev:4443/live"));
	assert(MoQExtractTlsOrigin("http://relay/live") == std::nullopt);
	assert(MoQExtractTlsOrigin("unix:///tmp/relay.sock?path=%2Flive") == std::nullopt);
	assert(MoQSameRelayOrigin("https://Relay/live", "HTTPS://relay:443/other"));
	assert(MoQSameRelayOrigin("http://Relay/live", "HTTP://relay:80/other"));
	assert(MoQSameRelayOrigin("ws://Relay/live", "ws://relay:80/other"));
	assert(!MoQSameRelayOrigin("http://relay\\evil/live", "http://relay/other"));
	assert(MoQSameRelayOrigin("https://[2001:DB8::1]/a", "https://[2001:db8::1]:443/b"));
	assert(!MoQSameRelayOrigin("https://relay:4443/a", "https://relay:443/b"));
	assert(MoQSameRelayOrigin("unix:///tmp/relay.sock?path=%2Fa", "UNIX:///tmp/relay.sock?path=%2Fb"));
	assert(!MoQSameRelayOrigin("unix:///tmp/a", "unix:///tmp/b"));

	assert(MoQRedactUrl("https://user:p@ss@relay:4443/live?jwt=old") == "https://relay:4443");
	assert(MoQRedactUrlKeepPath("https://user:p@ss@relay:4443/live/a?jwt=old#frag") == "https://relay:4443/live/a");
	assert(MoQRedactUrlKeepPath("https://user:pass@relay") == "https://relay");
	assert(MoQRedactUrlKeepPath("https://relay?jwt=old") == "https://relay");
	assert(MoQRedactUrlKeepPath("unix:///run/relay.sock?path=%2F%3Fjwt%3Dold") == "unix:///run/relay.sock");
	// None of these name a host the way they look, so no part of them is safe to show.
	for (const char *url : {"https://user:pa/ss@relay/live", "https://user:pa?ss@relay/live",
				"https:///user:pass@relay/live", "https:/user:pass@relay/live"})
		assert(MoQRedactUrlKeepPath(url) == "(redacted relay URL)");
	assert(MoQRedactBroadcast("room/cam.hang?jwt=old#frag") == "room/cam.hang");
	assert(MoQRedactBroadcast("room/cam.hang#frag?jwt=old") == "room/cam.hang");
	assert(MoQRedactBroadcast("").empty());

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
	std::puts("relay URL schemes, tokens and redaction: ok");
}
