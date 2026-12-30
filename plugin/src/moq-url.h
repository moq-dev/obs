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

inline std::string MoQLowerAscii(std::string_view value)
{
	std::string result(value);
	for (char &c : result) {
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	}
	return result;
}

inline bool MoQHasOriginWhitespace(std::string_view value)
{
	for (unsigned char c : value) {
		if (c <= 0x20 || c == 0x7f)
			return true;
	}
	return false;
}

inline std::optional<unsigned int> MoQOriginPort(std::string_view value)
{
	if (value.empty())
		return {};
	unsigned int port = 0;
	const char *begin = value.data();
	const char *end = begin + value.size();
	const auto parsed = std::from_chars(begin, end, port, 10);
	if (parsed.ec != std::errc{} || parsed.ptr != end || port == 0 || port > 65535)
		return {};
	return port;
}

// Normalize the origin used to scope development-only TLS overrides. The input is
// deliberately stricter than a general URL because it is persisted as a security
// boundary and must never accidentally include a path or credential.
inline std::optional<std::string> MoQNormalizeTlsOrigin(std::string_view origin)
{
	if (origin.empty() || MoQHasOriginWhitespace(origin) || origin.find('\\') != origin.npos)
		return {};
	const size_t scheme_end = origin.find("://");
	if (scheme_end == origin.npos || scheme_end == 0)
		return {};
	const std::string scheme = MoQLowerAscii(origin.substr(0, scheme_end));
	if (scheme != "https" && scheme != "wss" && scheme != "moqt" && scheme != "moql" && scheme != "tls")
		return {};
	const std::string_view authority = origin.substr(scheme_end + 3);
	if (authority.empty() || authority.find_first_of("/@?#*") != authority.npos)
		return {};

	std::string host;
	std::optional<unsigned int> port;
	if (authority.front() == '[') {
		const size_t close = authority.find(']');
		if (close == authority.npos || close == 1)
			return {};
		const std::string_view literal = authority.substr(1, close - 1);
		if (literal.find(':') == literal.npos || literal.find(":::") != literal.npos)
			return {};
		for (const char c : literal) {
			if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == ':' ||
			      c == '.'))
				return {};
		}
		host = MoQLowerAscii(authority.substr(0, close + 1));
		const std::string_view rest = authority.substr(close + 1);
		if (!rest.empty()) {
			if (rest.front() != ':' || rest.size() == 1)
				return {};
			port = MoQOriginPort(rest.substr(1));
			if (!port)
				return {};
		}
		if (authority.find('[', 1) != authority.npos || authority.find(']', close + 1) != authority.npos)
			return {};
	} else {
		if (authority.find_first_of("[]") != authority.npos)
			return {};
		const size_t colon = authority.find(':');
		if (colon == authority.npos) {
			host = MoQLowerAscii(authority);
		} else {
			if (authority.find(':', colon + 1) != authority.npos || colon == 0)
				return {};
			host = MoQLowerAscii(authority.substr(0, colon));
			port = MoQOriginPort(authority.substr(colon + 1));
			if (!port)
				return {};
		}
	}
	if (host.empty() || (scheme == "tls" && !port))
		return {};
	if (port && *port == 443 && scheme != "tls")
		port.reset();
	std::string result = scheme + "://" + host;
	if (port.has_value()) {
		const unsigned int value = port.value();
		result += ":" + std::to_string(value);
	}
	return result;
}

// Extract the TLS origin from a full relay URL, dropping credentials and the
// request path before applying the strict origin normalization above.
inline std::optional<std::string> MoQExtractTlsOrigin(std::string_view url)
{
	if (url.find('\\') != url.npos)
		return {};
	while (!url.empty() && static_cast<unsigned char>(url.front()) <= ' ')
		url.remove_prefix(1);
	const std::string scheme = MoQDialScheme(url);
	if (scheme != "https" && scheme != "wss" && scheme != "moqt" && scheme != "moql" && scheme != "tls")
		return {};
	const size_t scheme_end = url.find("://");
	if (scheme_end == url.npos || scheme_end != scheme.size())
		return {};
	const size_t authority_start = scheme_end + 3;
	const size_t authority_end = url.find_first_of("/?#", authority_start);
	std::string authority(
		url.substr(authority_start, authority_end == url.npos ? url.npos : authority_end - authority_start));
	const size_t at = authority.rfind('@');
	if (at != authority.npos)
		authority.erase(0, at + 1);
	if (authority.empty())
		return {};
	return MoQNormalizeTlsOrigin(scheme + "://" + authority);
}

// Compare the normalized relay origins used when carrying forward hidden
// connection settings. Unix origins are keyed by their socket path.
inline bool MoQSameRelayOrigin(std::string_view a, std::string_view b)
{
	const std::string scheme_a = MoQLowerAscii(MoQDialScheme(a));
	const std::string scheme_b = MoQLowerAscii(MoQDialScheme(b));
	if (scheme_a.empty() || scheme_a != scheme_b)
		return false;
	if (scheme_a == "unix") {
		auto unix_origin = [](std::string_view value) {
			while (!value.empty() && static_cast<unsigned char>(value.front()) <= ' ')
				value.remove_prefix(1);
			const size_t end = value.find_first_of("?#");
			value = value.substr(0, end == value.npos ? value.size() : end);
			const size_t colon = value.find(':');
			return std::string("unix:") +
			       std::string(colon == value.npos ? value : value.substr(colon + 1));
		};
		return unix_origin(a) == unix_origin(b);
	}
	if (const auto origin_a = MoQExtractTlsOrigin(a))
		return MoQExtractTlsOrigin(b) == origin_a;
	// Cleartext schemes still need stable origin comparison for key logging and
	// protocol-version carry-over, but never participate in TLS override matching.
	if (!MoQIsCleartextScheme(scheme_a))
		return false;
	if (a.find('\\') != a.npos || b.find('\\') != b.npos)
		return false;
	const size_t start_a = a.find("://");
	const size_t start_b = b.find("://");
	if (start_a == a.npos || start_b == b.npos)
		return false;
	const size_t auth_end_a = a.find_first_of("/?#", start_a + 3);
	const size_t auth_end_b = b.find_first_of("/?#", start_b + 3);
	std::string authority_a(a.substr(start_a + 3, auth_end_a == a.npos ? a.npos : auth_end_a - start_a - 3));
	std::string authority_b(b.substr(start_b + 3, auth_end_b == b.npos ? b.npos : auth_end_b - start_b - 3));
	const size_t at_a = authority_a.rfind('@');
	const size_t at_b = authority_b.rfind('@');
	if (at_a != authority_a.npos)
		authority_a.erase(0, at_a + 1);
	if (at_b != authority_b.npos)
		authority_b.erase(0, at_b + 1);
	if ((scheme_a == "http" || scheme_a == "ws") && authority_a.size() > 3 &&
	    authority_a.compare(authority_a.size() - 3, 3, ":80") == 0)
		authority_a.resize(authority_a.size() - 3);
	if ((scheme_a == "http" || scheme_a == "ws") && authority_b.size() > 3 &&
	    authority_b.compare(authority_b.size() - 3, 3, ":80") == 0)
		authority_b.resize(authority_b.size() - 3);
	return MoQLowerAscii(scheme_a + "://" + authority_a) == MoQLowerAscii(scheme_b + "://" + authority_b);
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

struct MoQJwtQueryInfo {
	bool present = false;
	bool duplicate = false;
	bool nul = false;
	bool malformed = false;
};

inline MoQJwtQueryInfo MoQInspectJwt(std::string_view target)
{
	MoQJwtQueryInfo result;
	const size_t query_start = target.find('?');
	if (query_start == target.npos)
		return result;
	std::string_view query = target.substr(query_start + 1);
	while (!query.empty()) {
		const size_t end = query.find('&');
		const std::string_view pair = query.substr(0, end);
		const size_t equals = pair.find('=');
		const std::string key = MoQFormDecode(pair.substr(0, equals));
		std::string normalized_key;
		bool stripped_control = false;
		for (const char c : key) {
			if (c == '\t' || c == '\r' || c == '\n') {
				stripped_control = true;
				continue;
			}
			normalized_key += c;
		}
		if (normalized_key == "jwt") {
			if (stripped_control)
				result.malformed = true;
			if (result.present)
				result.duplicate = true;
			result.present = true;
			const std::string value = equals == pair.npos ? std::string()
								      : MoQFormDecode(pair.substr(equals + 1));
			if (value.find('\0') != value.npos)
				result.nul = true;
		}
		if (end == query.npos)
			break;
		query.remove_prefix(end + 1);
	}
	return result;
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
	if (MoQIsCleartextScheme(scheme)) {
		std::string_view trimmed = url;
		while (!trimmed.empty() && static_cast<unsigned char>(trimmed.front()) <= ' ')
			trimmed.remove_prefix(1);
		const size_t scheme_end = trimmed.find("://");
		if (scheme_end == trimmed.npos) {
			if (trimmed.find('@', scheme.size() + 1) != trimmed.npos)
				return "Cleartext relay URL must not contain userinfo";
			return "A valid relay URL is required";
		}
		const size_t authority_start = scheme_end + 3;
		const size_t authority_end = trimmed.find_first_of("/?#", authority_start);
		const std::string_view authority =
			trimmed.substr(authority_start,
				       authority_end == trimmed.npos ? trimmed.npos : authority_end - authority_start);
		if (authority.find('@') != authority.npos)
			return "Cleartext relay URL must not contain userinfo";
	}
	std::string target(url.substr(0, url.find('#')));
	if (scheme == "unix")
		target = MoQQueryValue(target, "path").value_or("");
	const MoQJwtQueryInfo jwt = MoQInspectJwt(target);
	if (jwt.duplicate || jwt.nul || jwt.malformed)
		return "Relay URL contains an invalid or duplicate jwt parameter";
	if (MoQIsCleartextScheme(scheme) && (!token.empty() || jwt.present))
		return "Bearer token requires a secure relay URL";
	if (token.empty())
		return {};
	// A query token would override the configured token on every reconnect. Unix dials
	// carry the request target in the URL's path query parameter.
	if (jwt.present)
		return "Remove the URL's jwt parameter before setting a bearer token";
	return {};
}
