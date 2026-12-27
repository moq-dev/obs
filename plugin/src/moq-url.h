// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <charconv>
#include <optional>
#include <string>
#include <string_view>

// Relay URLs can embed credentials (userinfo) or a query/path token, and OBS
// logs are frequently shared for support. Reduce a URL to scheme://host[:port]
// for logging so secrets never reach persistent logs.
inline std::string MoQRedactUrl(const std::string &url)
{
	if (url.empty())
		return "(empty)";

	size_t scheme = url.find("://");
	std::string prefix = (scheme == std::string::npos) ? "" : url.substr(0, scheme + 3);
	size_t rest = (scheme == std::string::npos) ? 0 : scheme + 3;

	// The authority ends at the first '/', '?' or '#'.
	size_t auth_end = url.find_first_of("/?#", rest);
	std::string authority = url.substr(rest, auth_end == std::string::npos ? std::string::npos : auth_end - rest);

	// Drop any userinfo (user:pass@). Use the last '@' so an unescaped '@' in a
	// password can't leave part of it behind.
	size_t at = authority.rfind('@');
	if (at != std::string::npos)
		authority = authority.substr(at + 1);

	return prefix + authority;
}

inline std::string MoQRedactUrl(const char *url)
{
	if (!url || !*url)
		return "(null)";
	return MoQRedactUrl(std::string(url));
}

// A broadcast name without the query or fragment that may carry a token.
inline std::string MoQRedactBroadcast(std::string_view name)
{
	return std::string(name.substr(0, name.find_first_of("?#")));
}

// MoQRedactUrl plus the path, which the dock shows because it is part of the broadcast.
inline std::string MoQRedactUrlKeepPath(const std::string &url)
{
	const size_t scheme = url.find("://");
	const size_t end = url.find_first_of("/?#", scheme == std::string::npos ? 0 : scheme + 3);
	if (end == std::string::npos)
		return MoQRedactUrl(url);
	// An '@' past the authority can end a password holding an unescaped '/', '?' or '#'.
	if (url.find('@', end) != std::string::npos)
		return "(redacted relay URL)";
	return MoQRedactUrl(url) + MoQRedactBroadcast(std::string_view(url).substr(end));
}

// The URL's scheme in lowercase, or empty when it has none. https races WebTransport and
// WebSocket, so this does not name the transport in use.
inline std::string MoQDialScheme(std::string_view url)
{
	// The client's URL parser skips leading spaces and control characters too.
	while (!url.empty() && static_cast<unsigned char>(url.front()) <= ' ')
		url.remove_prefix(1);
	const auto colon = url.find(':');
	std::string scheme(url.substr(0, colon == url.npos ? 0 : colon));
	for (char &c : scheme) {
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	}
	return scheme;
}

// Whether a lowercase scheme would expose a token on the network.
inline bool MoQIsCleartextScheme(std::string_view scheme)
{
	return scheme == "http" || scheme == "ws" || scheme == "tcp";
}

// The relay interprets query keys and values as form-encoded UTF-8.
inline std::string MoQFormDecode(std::string_view input)
{
	std::string result;
	for (size_t i = 0; i < input.size(); ++i) {
		if (input[i] == '%' && input.size() - i >= 3) {
			unsigned char byte;
			const char *end = input.data() + i + 3;
			auto hex = std::from_chars(end - 2, end, byte, 16);
			if (hex.ec == std::errc{} && hex.ptr == end) {
				result += static_cast<char>(byte);
				i += 2;
				continue;
			}
		}
		result += input[i] == '+' ? ' ' : input[i];
	}
	return result;
}

// Return the original query pair, so removing a credential never re-encodes
// other query parameters or changes their order.
inline std::optional<std::string_view> MoQQueryPair(std::string_view target, std::string_view key)
{
	const auto start = target.find('?');
	if (start == target.npos)
		return {};
	auto query = target.substr(start + 1);
	while (!query.empty()) {
		const auto end = query.find('&');
		const auto pair = query.substr(0, end);
		if (MoQFormDecode(pair.substr(0, pair.find('='))) == key)
			return pair;
		if (end == query.npos)
			break;
		query.remove_prefix(end + 1);
	}
	return {};
}

inline std::optional<std::string> MoQQueryValue(std::string_view target, std::string_view key)
{
	const auto pair = MoQQueryPair(target, key);
	if (!pair)
		return {};
	const auto eq = pair->find('=');
	return eq == pair->npos ? std::string{} : MoQFormDecode(pair->substr(eq + 1));
}

// Remove the URL credential before the first dial. Otherwise the pinned
// client's reconnects keep using it even after a live token renewal.
inline bool MoQPeelJwt(std::string &url, std::string &token)
{
	const auto base = std::string_view(url).substr(0, url.find('#'));
	const bool unixSocket = MoQDialScheme(base) == "unix";
	// unix: uses the first form-encoded path as the HTTP request target.
	const auto path = unixSocket ? MoQQueryPair(base, "path") : std::nullopt;
	std::string target = unixSocket ? MoQQueryValue(base, "path").value_or("") : std::string(base);
	const auto jwt = MoQQueryPair(target, "jwt");
	if (!jwt)
		return true;
	const auto credential = MoQQueryValue(target, "jwt").value();
	const size_t start = jwt->data() - target.data();
	const size_t end = start + jwt->size();
	// A pair is always preceded by '?' or '&'. Keep '?' if more pairs follow.
	const bool keepQuestion = target[start - 1] == '?' && end < target.size();
	target.erase(keepQuestion ? start : start - 1, jwt->size() + 1);
	if (MoQQueryPair(target, "jwt") || credential.find('\0') != credential.npos)
		return false;

	if (path) {
		// Only the changed request target needs encoding, leaving other
		// socket parameters and the outer fragment exactly as supplied.
		static constexpr char hex[] = "0123456789ABCDEF";
		std::string encoded;
		for (unsigned char c : target) {
			if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
			    c == '_' || c == '.' || c == '~') {
				encoded += static_cast<char>(c);
			} else {
				encoded += '%';
				encoded += hex[c >> 4];
				encoded += hex[c & 15];
			}
		}
		const size_t offset = path->find('=') + 1;
		url.replace(path->data() - url.data() + offset, path->size() - offset, encoded);
	} else {
		url.replace(0, base.size(), target);
	}
	token = credential;
	return true;
}

// Why a relay URL cannot be dialed with `token` (empty for none), or empty when it can.
inline std::string MoQValidateRelayUrl(std::string_view url, std::string_view token)
{
	const std::string scheme = MoQDialScheme(url);
	if (scheme.empty())
		return "A valid relay URL is required";
	// moq-tokio reports an unsupported scheme like a transient dial failure, so refuse it here.
	bool supported = false;
	for (const char *known : {"http", "https", "ws", "wss", "moqt", "moql", "tcp", "tls", "unix"})
		supported = supported || scheme == known;
	if (!supported)
		return "Unsupported relay URL scheme";
	if (token.empty())
		return {};
	if (MoQIsCleartextScheme(scheme))
		return "Bearer token requires a secure relay URL";
	// A query token would override the configured token on every reconnect. Unix dials
	// carry the request target in the URL's path query parameter.
	std::string target(url.substr(0, url.find('#')));
	if (scheme == "unix")
		target = MoQQueryValue(target, "path").value_or("");
	if (MoQQueryValue(target, "jwt"))
		return "Remove the URL's jwt parameter before setting a bearer token";
	return {};
}
