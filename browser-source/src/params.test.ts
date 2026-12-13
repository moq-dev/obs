import { describe, expect, test } from "bun:test";
import { ParamsError, parse } from "./params.ts";

const page = (search: string) => new URL(`http://localhost:3000/${search}`);

describe("parse", () => {
	test("reads the relay, broadcast, and flags", () => {
		const params = parse(page("?url=https://cdn.moq.dev/demo&broadcast=bbb.hang&muted=1&debug"));
		expect(params.url.href).toBe("https://cdn.moq.dev/demo");
		expect(params.broadcast).toBe("bbb.hang");
		expect(params.muted).toBe(true);
		expect(params.debug).toBe(true);
		expect(params.token).toBeUndefined();
	});

	test("defaults to the relay URL's own path, unmuted, without stats", () => {
		const params = parse(page("?url=https://cdn.moq.dev/demo/bbb.hang"));
		expect(params.broadcast).toBe("");
		expect(params.muted).toBe(false);
		expect(params.debug).toBe(false);
	});

	test("prefers the fragment token over the query", () => {
		const params = parse(page("?url=https://relay.example&token=query#token=fragment"));
		expect(params.token).toBe("fragment");
		expect(parse(page("?url=https://relay.example&token=query")).token).toBe("query");
	});

	test("ignores OBS drag-and-drop hints", () => {
		const params = parse(page("?url=https://relay.example&layer-name=Guest&layer-width=1920&layer-height=1080"));
		expect(params.url.href).toBe("https://relay.example/");
	});

	test.each([
		["", "missing"],
		["?url=nope", "invalid"],
		["?url=ftp://relay.example", "http(s)"],
		["?url=http://localhost:4443#token=jwt", "https"],
		["?url=https://relay.example#token=", "empty"],
		["?url=https://relay.example&muted=yes", "muted"],
	])("refuses %s", (search, message) => {
		expect(() => parse(page(search))).toThrow(ParamsError);
		expect(() => parse(page(search))).toThrow(message);
	});
});
