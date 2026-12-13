/** What the Browser Source page plays, parsed from its own URL. */
export interface Params {
	/** The relay to connect to. */
	url: URL;
	/** The broadcast path under the relay URL; empty plays the URL's own path. */
	broadcast: string;
	/** A bearer token presented to the relay, kept out of the relay URL. */
	token: string | undefined;
	/** Start with audio muted. */
	muted: boolean;
	/** Show the stats and capability overlay. */
	debug: boolean;
}

/** The page URL could not be played; `message` says which parameter to fix. */
export class ParamsError extends Error {
	override name = "ParamsError";
}

/**
 * Parse the page URL: `?url=<relay>&broadcast=<path>&muted=1&debug=1#token=<jwt>`.
 *
 * The token belongs in the fragment, which browsers never send to the page's server; `?token=` is
 * accepted too for hosts that drop fragments. OBS's drag-and-drop hints (`layer-name`,
 * `layer-width`, `layer-height`) are read by OBS itself, so they are allowed and ignored here.
 */
export function parse(page: URL): Params {
	const query = page.searchParams;
	const fragment = new URLSearchParams(page.hash.slice(1));

	const raw = query.get("url");
	if (!raw) throw new ParamsError("missing ?url=<relay URL>");
	let url: URL;
	try {
		url = new URL(raw);
	} catch {
		throw new ParamsError(`invalid relay url: ${raw}`);
	}
	if (url.protocol !== "https:" && url.protocol !== "http:") {
		throw new ParamsError(`relay url must be http(s): ${raw}`);
	}

	const token = fragment.get("token") ?? query.get("token") ?? undefined;
	if (token !== undefined) {
		if (token === "") throw new ParamsError("empty token");
		// Matches the native MoQ Source: a bearer token never crosses the network in the clear.
		if (url.protocol !== "https:") throw new ParamsError("a token requires an https relay url");
	}

	return {
		url,
		broadcast: query.get("broadcast") ?? "",
		token,
		muted: flag(query, "muted"),
		debug: flag(query, "debug"),
	};
}

function flag(query: URLSearchParams, name: string): boolean {
	const value = query.get(name);
	switch (value) {
		case null:
		case "0":
		case "false":
			return false;
		case "":
		case "1":
		case "true":
			return true;
		default:
			throw new ParamsError(`?${name} must be 1 or 0, not ${value}`);
	}
}
