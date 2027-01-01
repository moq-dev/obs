import { afterEach, beforeEach, expect, test } from "bun:test";
import { getEventListeners } from "node:events";
import { Duration, sleep } from "@moq/clock";
import { Manual } from "@moq/clock/test";
import * as fc from "fast-check";
import { FakeObs, type FakeOptions, type Logged } from "./fake.test-util.ts";
import {
	BrowserStallError,
	type Config,
	ConnectError,
	connect,
	type Ignored,
	type Obs,
	RequestError,
	type SceneTarget,
	type StreamState,
} from "./index.ts";

let clock: Manual;
let installed: { close(): void };
let fake: FakeObs;
let restore: Disposable;

beforeEach(() => {
	clock = new Manual();
	installed = clock.install();
});

afterEach(() => {
	restore?.[Symbol.dispose]();
	installed.close();
});

function obs(options: FakeOptions = {}) {
	fake = new FakeObs(options);
	restore = fake.install();
	return fake;
}

async function reason(promise: Promise<unknown>): Promise<string> {
	const error = await promise.then(
		() => undefined,
		(error: unknown) => error,
	);
	if (!(error instanceof ConnectError)) throw new Error(`expected a ConnectError, got ${String(error)}`);
	return error.reason;
}

const MOQ: Config = {
	destination: { kind: "moq", url: "https://relay.example/anon", broadcast: "me.hang", renditions: 3 },
};

const RTMP: Config["destination"] = { kind: "rtmp", server: "rtmps://live.example/app", key: "key" };
const WHIP: Config["destination"] = { kind: "whip", url: "https://whip.example/live" };

test("authenticates with the password", async () => {
	obs({ password: "secret" });
	const client = await connect({ password: "secret" });
	expect(client.version).toEqual({ obs: "33.0.3", websocket: "5.7.4" });
	expect(client.plugin).toBe(true);
	expect(client.stream.peek()).toBe("stopped");
	client.close();
	expect(await client.closed).toBeNull();
});

test("tells each connect failure apart", async () => {
	obs({ password: "secret" });
	expect(await reason(connect({ password: "wrong" }))).toBe("refused");
	expect(await reason(connect())).toBe("refused");

	restore[Symbol.dispose]();
	obs({ refuse: "unreachable" });
	expect(await reason(connect())).toBe("unreachable");

	restore[Symbol.dispose]();
	obs({ refuse: "throw" });
	expect(await reason(connect())).toBe("blocked");
});

test("reports a loopback prompt the user refused or left unanswered as denied", async () => {
	obs({ refuse: "unreachable" });
	const permissions = Object.getOwnPropertyDescriptor(globalThis.navigator, "permissions");
	const location = Object.getOwnPropertyDescriptor(globalThis, "location");
	let state: PermissionState = "denied";
	Object.defineProperty(globalThis.navigator, "permissions", {
		configurable: true,
		value: {
			query: async ({ name }: { name: string }) => {
				if (name !== "loopback-network") throw new TypeError("unknown permission");
				return { state };
			},
		},
	});
	Object.defineProperty(globalThis, "location", { configurable: true, value: new URL("https://site.example/") });
	try {
		expect(await reason(connect())).toBe("denied");
		state = "prompt";
		expect(await reason(connect())).toBe("denied");
		state = "granted";
		expect(await reason(connect())).toBe("unreachable");

		// A page served from loopback needs no permission, so a prompt state means nothing there.
		state = "prompt";
		Object.defineProperty(globalThis, "location", { configurable: true, value: new URL("http://localhost:5173/") });
		expect(await reason(connect())).toBe("unreachable");
	} finally {
		if (permissions) Object.defineProperty(globalThis.navigator, "permissions", permissions);
		else delete (globalThis.navigator as { permissions?: unknown }).permissions;
		if (location) Object.defineProperty(globalThis, "location", location);
		else delete (globalThis as { location?: unknown }).location;
	}
});

test("aborting a silent connection releases the handshake", async () => {
	obs({ silent: true });
	const abort = new AbortController();
	const pending = connect({ signal: abort.signal });
	await Promise.resolve();
	abort.abort(new Error("cancel connection"));
	await expect(pending).rejects.toThrow("cancel connection");
	await expect(connect({ signal: abort.signal })).rejects.toThrow("cancel connection");
});

test("gives up on a server that never says Hello", async () => {
	obs({ silent: true });
	const pending = reason(connect());
	await clock.advance(Duration.secs(5));
	expect(await pending).toBe("unsupported");
});

test("rejects a port outside the valid range", async () => {
	obs();
	await expect(connect({ port: 0 })).rejects.toThrow(RangeError);
	await expect(connect({ port: 65536 })).rejects.toThrow(RangeError);
});

test("puts a MoQ destination in a new profile and reloads it for the layers", async () => {
	obs();
	const client = await connect();
	const configured = await client.configure({
		...MOQ,
		destination: { ...MOQ.destination, kind: "moq", token: "jwt" } as Config["destination"],
		video: { size: { width: 1280, height: 720 }, fps: 60, bitrate: 3_000_000 },
		audio: { bitrate: 128_000 },
	});

	expect(configured).toEqual({ profile: "MoQ", encoder: "x264", ignored: [] });
	expect(fake.current).toBe("MoQ");
	expect(fake.profiles.get("Untitled")?.size).toBe(0);
	expect(fake.service).toEqual({
		type: "moq_service",
		settings: {
			server: "https://relay.example/anon",
			key: "me.hang",
			bearer_token: "jwt",
			insecure_tls: false,
			insecure_tls_origin: "",
			keylog: false,
			protocol_version: "",
		},
	});
	expect(fake.video).toMatchObject({ outputWidth: 1280, outputHeight: 720, fpsNumerator: 60, fpsDenominator: 1 });
	// The canvas stays the one the scenes were laid out on, not the monitor's.
	expect(fake.video).toMatchObject({ baseWidth: 1080, baseHeight: 1920 });
	expect(fake.param("Stream1", "WHIPSimulcastTotalLayers")).toBe("3");
	expect(fake.param("SimpleOutput", "VBitrate")).toBe("3000");
	expect(fake.param("SimpleOutput", "ABitrate")).toBe("128");
	// x264 reads these after the service's keyframe interval, so they follow the new fps.
	expect(fake.param("SimpleOutput", "x264Settings")).toContain("bframes=0");
	expect(fake.param("SimpleOutput", "x264Settings")).toContain("keyint=120");
	expect(fake.param("Output", "DelayEnable")).toBe("false");

	// The reload went through the other profile, after every write.
	const types = fake.log.map((entry) => entry.type);
	const switches = fake.log
		.filter((entry) => entry.type === "SetCurrentProfile")
		.map((entry) => entry.data?.profileName);
	expect(switches).toEqual(["Untitled", "MoQ"]);
	const settings = fake.log.filter((entry) => entry.type === "SetProfileParameter" && entry.data?.parameterValue);
	expect(fake.log.indexOf(settings[settings.length - 1])).toBeLessThan(types.indexOf("SetCurrentProfile"));
	expect(fake.layersFresh).toBe(true);
	// The marker is cleared once the reload is done.
	const cleared = fake.log.findIndex(
		(entry) => entry.data?.parameterName === "PendingReload" && entry.data.parameterValue === null,
	);
	expect(cleared).toBeGreaterThan(types.lastIndexOf("SetCurrentProfile"));
	expect(fake.param("MoQ", "PendingReload")).toBeNull();
	client.close();
});

test("a new profile starts from the current profile's video", async () => {
	obs();
	const before = { ...fake.video };
	const client = await connect();
	await client.configure(MOQ);
	expect(fake.current).toBe("MoQ");
	expect(fake.video).toEqual(before);
	client.close();
});

test("inherits the source profile's hardware encoder into a new profile", async () => {
	obs();
	fake.profiles.get("Untitled")?.set("SimpleOutput.StreamEncoder", "nvenc");
	const client = await connect();
	expect((await client.configure(MOQ)).encoder).toBe("nvenc");
	expect(fake.profiles.get("MoQ")?.get("SimpleOutput.StreamEncoder")).toBe("nvenc");
	client.close();
});

test.each(["x264", "", null, "qsv"])("reports the effective Simple encoder for default %s", async (encoder) => {
	obs({ encoder });
	const client = await connect();
	const configured = await client.configure({ ...MOQ, profile: "Untitled" });
	expect(configured).toEqual({ profile: "Untitled", encoder: encoder || "x264", ignored: [] });
	client.close();
});

test("a retry keeps the copied video and encoder after a dropped creation", async () => {
	obs({ quitAfter: (type) => type === "CreateProfile" });
	fake.profiles.get("Untitled")?.set("SimpleOutput.StreamEncoder", "apple_h264");
	fake.profiles.get("Untitled")?.set("Audio.SampleRate", "44100");
	fake.profiles.get("Untitled")?.set("Audio.ChannelSetup", "Mono");
	const before = { ...fake.video };
	const first = await connect();
	await expect(first.configure(MOQ)).rejects.toThrow();
	expect(fake.profiles.has("MoQ")).toBe(true);

	fake.options.quitAfter = undefined;
	const client = await connect();
	await client.configure(MOQ);
	expect(fake.current).toBe("MoQ");
	expect(fake.video).toEqual(before);
	expect(fake.param("SimpleOutput", "StreamEncoder")).toBe("apple_h264");
	expect(fake.param("Audio", "SampleRate")).toBe("44100");
	expect(fake.param("Audio", "ChannelSetup")).toBe("Mono");
	expect(fake.persistent.get("moq.inherited")).toEqual({});
	client.close();
});

test("runs concurrent configures one after another", async () => {
	obs();
	fake.profiles.set("A", new Map());
	fake.profiles.set("B", new Map());
	const client = await connect();
	const a = client.configure({ ...MOQ, profile: "A", video: { bitrate: 1_000_000 } });
	const b = client.configure({ ...MOQ, profile: "B", video: { bitrate: 2_000_000 } });
	expect((await a).profile).toBe("A");
	expect((await b).profile).toBe("B");
	expect(fake.profiles.get("A")?.get("SimpleOutput.VBitrate")).toBe("1000");
	expect(fake.profiles.get("B")?.get("SimpleOutput.VBitrate")).toBe("2000");
	expect(fake.current).toBe("B");
	client.close();
});

test("changes only the video settings that differ", async () => {
	obs();
	const client = await connect();
	await client.configure(MOQ);
	// A canvas obs-websocket can't set must not ride along with a frame rate change.
	fake.video.baseWidth = 5120;
	fake.log = [];
	await client.configure({ ...MOQ, video: { fps: 60 } });
	const set = fake.log.find((entry) => entry.type === "SetVideoSettings");
	expect(set?.data).toEqual({ fpsNumerator: 60, fpsDenominator: 1 });
	client.close();
});

test("refuses a new profile for a canvas obs-websocket can't copy", async () => {
	obs();
	fake.video.baseWidth = 5120;
	const client = await connect();
	await expect(client.configure(MOQ)).rejects.toThrow("larger than obs-websocket can copy");
	expect(fake.profiles.has("MoQ")).toBe(false);
	client.close();
});

test("a retry finishes a reload the connection dropped before", async () => {
	obs({
		quitAfter: (type, data) => type === "SetProfileParameter" && data?.parameterName === "DelayEnable",
	});
	const first = await connect();
	await expect(first.configure(MOQ)).rejects.toThrow();
	expect(fake.layersFresh).toBe(false);

	// Every setting is already written, so only the marker shows the reload is owed.
	fake.options.quitAfter = undefined;
	const client = await connect();
	fake.log = [];
	await client.configure(MOQ);
	expect(fake.log.map((entry) => entry.type)).not.toContain("SetVideoSettings");
	expect(fake.layersFresh).toBe(true);
	expect(fake.param("MoQ", "PendingReload")).toBeNull();
	client.close();
});

test("leaves an up-to-date profile alone", async () => {
	obs();
	const client = await connect();
	const publish = { ...MOQ, video: { size: { width: 1280, height: 720 }, fps: 30 } };
	await client.configure(publish);
	fake.log = [];

	// A token change rewrites the service but needs no reload or video reset.
	await client.configure({
		...publish,
		destination: { ...MOQ.destination, kind: "moq", token: "new" } as Config["destination"],
	});
	const types = fake.log.map((entry) => entry.type);
	expect(types).not.toContain("SetCurrentProfile");
	expect(types).not.toContain("SetVideoSettings");
	expect(types).not.toContain("CreateProfile");
	expect(fake.service.settings.bearer_token).toBe("new");

	// Dropping the token clears the one OBS would otherwise keep.
	await client.configure(publish);
	expect(fake.service.settings.bearer_token).toBe("");
	client.close();
});

test("a video change with layers reloads the profile so the layers follow it", async () => {
	obs();
	const client = await connect();
	await client.configure(MOQ);
	fake.log = [];

	await client.configure({ ...MOQ, video: { size: { width: 640, height: 360 } } });
	const types = fake.log.map((entry) => entry.type);
	expect(types.indexOf("SetVideoSettings")).toBeLessThan(types.indexOf("SetCurrentProfile"));
	expect(fake.layersFresh).toBe(true);

	// One layer has nothing to go stale, so it skips the reload.
	await client.configure({
		...MOQ,
		destination: { ...MOQ.destination, kind: "moq", renditions: 1 } as Config["destination"],
	});
	fake.log = [];
	await client.configure({
		...MOQ,
		destination: { ...MOQ.destination, kind: "moq", renditions: 1 } as Config["destination"],
		video: { fps: 60 },
	});
	expect(fake.log.map((entry) => entry.type)).not.toContain("SetCurrentProfile");
	client.close();
});

test("reloads a single profile through a scratch profile", async () => {
	obs();
	fake.profiles.get("Untitled")?.set("Audio.SampleRate", "44100");
	fake.profiles.get("Untitled")?.set("Audio.ChannelSetup", "Mono");
	const handle = fake.handle.bind(fake);
	fake.handle = (type, data) => {
		if (
			type === "SetCurrentProfile" &&
			(fake.param("Audio", "SampleRate") !== "44100" || fake.param("Audio", "ChannelSetup") !== "Mono")
		) {
			throw [500, "OBS would ask for an audio restart"];
		}
		return handle(type, data);
	};
	const client = await connect();
	await client.configure({ ...MOQ, profile: "Untitled", video: { fps: 60 } });
	expect([...fake.profiles.keys()]).toEqual(["Untitled"]);
	expect(fake.current).toBe("Untitled");
	expect(fake.layersFresh).toBe(true);
	expect(fake.param("MoQ", "PendingReload")).toBeNull();
	client.close();
});

test.each([true, false])("cleans up a failed reload only if OBS switched back (%s)", async (switched) => {
	obs();
	const client = await connect();
	const handle = fake.handle.bind(fake);
	fake.handle = (type, data) => {
		if (type === "SetCurrentProfile") {
			if (switched) handle(type, data);
			throw [500, "switch failed"];
		}
		return handle(type, data);
	};
	await expect(client.configure({ ...MOQ, profile: "Untitled" })).rejects.toThrow("switch failed");
	expect(fake.profiles.get("Untitled")?.get("MoQ.PendingReload")).toBe("true");
	expect(fake.profiles.size).toBe(switched ? 1 : 2);
	expect(fake.log.some((entry) => entry.type === "RemoveProfile")).toBe(switched);
	client.close();
});

test("puts an RTMP destination in the profile with one rendition", async () => {
	obs({ plugin: false });
	const client = await connect();
	await client.configure({ destination: { kind: "rtmp", server: "rtmps://live.example/app", key: "key" } });
	expect(fake.service).toEqual({
		type: "rtmp_custom",
		settings: { server: "rtmps://live.example/app", key: "key", use_auth: false },
	});
	expect(fake.param("Stream1", "WHIPSimulcastTotalLayers")).toBe("1");
	// Over RTMP the profile is the only way to tune x264.
	expect(fake.param("SimpleOutput", "x264Settings")).toContain("bframes=0");
	expect(fake.param("SimpleOutput", "x264Settings")).toContain("keyint=60");
	client.close();
});

test("passes provider slashes and secure RTMP userinfo to OBS unchanged", async () => {
	obs({ plugin: false });
	const client = await connect();
	for (const server of [
		"rtmps://live.cloudflare.com:443/live/",
		"rtmps://user:pass@live.example/app",
		"rtmp://live.example/@app",
	]) {
		await client.configure({ destination: { kind: "rtmp", server, key: "key" } });
		expect(fake.service).toMatchObject({ settings: { server } });
	}
	client.close();
});

test("puts a WHIP destination in stock OBS and owns its audio encoder", async () => {
	obs({ plugin: false });
	const client = await connect();
	await client.configure({ destination: WHIP });
	expect(fake.service).toEqual({
		type: "whip_custom",
		settings: { server: "https://whip.example/live", bearer_token: "" },
	});
	expect(fake.param("Stream1", "WHIPSimulcastTotalLayers")).toBe("1");
	expect(fake.param("Stream1", "EnableMultitrackVideo")).toBe("false");
	expect(fake.param("Stream1", "MultitrackVideoConfigOverrideEnabled")).toBe("false");
	expect(fake.param("SimpleOutput", "StreamAudioEncoder")).toBe("opus");
	await client.configure({ destination: RTMP });
	expect(fake.param("SimpleOutput", "StreamAudioEncoder")).toBe("aac");
	await client.configure({ destination: WHIP });
	expect(fake.param("SimpleOutput", "StreamAudioEncoder")).toBe("opus");
	client.close();
});

test("validates WHIP URLs and tokens before touching OBS", async () => {
	obs();
	const client = await connect();
	fake.log = [];
	for (const [url, token] of [
		["http://whip.example/live", undefined],
		["https://user:pass@whip.example/live", undefined],
		["https://whip.example/live#", undefined],
		["https://whip.example/live", ""],
		["https://whip.example/live", " token"],
		["http://localhost/live", "token"],
		["https://whip.example/live\\path", undefined],
	] as [string, string | undefined][]) {
		await expect(
			client.configure({ destination: { kind: "whip", url, ...(token === undefined ? {} : { token }) } }),
		).rejects.toThrow(RangeError);
	}
	await client.configure({ destination: { kind: "whip", url: "http://localhost/live" } });
	await client.configure({ destination: { kind: "whip", url: "https://whip.example/live", token: "secret" } });
	expect(fake.log.filter((entry) => entry.type === "SetStreamServiceSettings")).toHaveLength(2);
	client.close();
});

test("BFS replays destination transitions and inherited audio encoders", async () => {
	type ProfileState = { destination: Config["destination"]["kind"] | "initial"; audio: "aac" | "opus" };
	const destinations: Config["destination"][] = [WHIP, RTMP, MOQ.destination];
	const queue: { state: ProfileState; path: Config["destination"][] }[] = [
		{ state: { destination: "initial", audio: "aac" }, path: [] },
	];
	const seen = new Set([JSON.stringify(queue[0].state)]);
	for (const { state, path } of queue) {
		for (const destination of destinations) {
			const nextAudio = destination.kind === "whip" ? "opus" : destination.kind === "rtmp" ? "aac" : state.audio;
			const next: ProfileState = { destination: destination.kind, audio: nextAudio };
			const nextPath = [...path, destination];
			obs({ plugin: true });
			const client = await connect();
			for (const step of nextPath) await client.configure({ destination: step });
			expect(fake.param("SimpleOutput", "StreamAudioEncoder")).toBe(next.audio);
			client.close();
			const key = JSON.stringify(next);
			if (path.length < 3 && !seen.has(key)) {
				seen.add(key);
				queue.push({ state: next, path: nextPath });
			}
		}
	}
});

test("writes and reloads an Enhanced Broadcasting Custom Config Override", async () => {
	obs({ plugin: false });
	const client = await connect();
	const multitrack = {
		status: { result: "success" },
		encoder_configurations: [{ type: "obs_x264", width: 1280, height: 720, settings: {} }],
		audio_configurations: { live: [{ codec: "aac", settings: {} }] },
		ingest_endpoints: [{ protocol: "RTMPS", url_template: "rtmps://live.example/app/{stream_key}" }],
	};
	const configured = await client.configure({ destination: { ...RTMP, multitrack }, video: { fps: 60 } });
	expect(configured).toEqual({ profile: "MoQ", ignored: [] });
	expect(fake.param("Stream1", "EnableMultitrackVideo")).toBe("true");
	expect(fake.param("Stream1", "MultitrackVideoConfigOverrideEnabled")).toBe("true");
	expect(fake.multitrackOverride).toEqual(multitrack);
	expect(fake.log.filter((entry) => entry.type === "SetCurrentProfile").length).toBeGreaterThan(0);
	await client.configure({ destination: RTMP });
	expect(fake.param("Stream1", "EnableMultitrackVideo")).toBe("false");
	expect(fake.param("Stream1", "MultitrackVideoConfigOverrideEnabled")).toBe("false");
	expect(fake.param("Stream1", "MultitrackVideoConfigOverride")).toBeNull();
	expect(fake.multitrackOverride).toBeUndefined();
	client.close();
});

test("rejects invalid multitrack overrides before touching OBS", async () => {
	obs();
	const client = await connect();
	const base = { destination: { ...RTMP, multitrack: {} } } as Config;
	for (const multitrack of [
		null,
		[],
		1,
		{ encoder_configurations: [], audio_configurations: { live: [{}] } },
		{ encoder_configurations: [{}], audio_configurations: { live: [] } },
		{ encoder_configurations: [{}], audio_configurations: { live: [{}] }, status: { result: "error" } },
		{
			encoder_configurations: [{}],
			audio_configurations: { live: [{}] },
			ingest_endpoints: [{ authentication: "secret", url_template: "rtmps://live.example/{stream_key}" }],
		},
		{
			encoder_configurations: [{}],
			audio_configurations: { live: [{}] },
			ingest_endpoints: [{ url_template: "rtmps://user:pass@live.example/{stream_key}" }],
		},
	] as unknown[]) {
		fake.log = [];
		await expect(client.configure({ ...base, destination: { ...RTMP, multitrack } } as Config)).rejects.toThrow(
			RangeError,
		);
		expect(fake.log).toEqual([]);
	}
	await expect(client.configure({ ...base, video: { bitrate: 100_000 } })).rejects.toThrow(RangeError);
	await expect(client.configure({ ...base, video: { size: { width: 640, height: 360 } } })).rejects.toThrow(
		RangeError,
	);
	await expect(client.configure({ ...base, audio: { bitrate: 128_000 } })).rejects.toThrow(RangeError);
	await fc.assert(
		fc.asyncProperty(
			fc.constantFrom<unknown>(
				{
					encoder_configurations: [{}],
					audio_configurations: { live: [{}] },
					ingest_endpoints: [{ url_template: "rtmps://user:pass@live.example/{stream_key}" }],
				},
				{
					encoder_configurations: [{}],
					audio_configurations: { live: [{}] },
					ingest_endpoints: [{ url_template: "rtmps://live.example/{stream_key}?token=secret" }],
				},
				{ encoder_configurations: [{}], audio_configurations: { live: [{}] }, status: { result: "error" } },
			),
			async (multitrack) => {
				fake.log = [];
				await expect(
					client.configure({ ...base, destination: { ...RTMP, multitrack } } as Config),
				).rejects.toThrow(RangeError);
				expect(fake.log).toEqual([]);
			},
		),
	);
	client.close();
});

test("always reloads an already-enabled multitrack profile", async () => {
	obs({ plugin: false });
	const multitrack = {
		encoder_configurations: [{ type: "obs_x264", settings: {} }],
		audio_configurations: { live: [{ codec: "aac", settings: {} }] },
		ingest_endpoints: [{ url_template: "rtmps://live.example/app/{stream_key}" }],
	};
	fake.profiles.set(
		"MoQ",
		new Map([
			["Stream1.WHIPSimulcastTotalLayers", "1"],
			["Stream1.EnableMultitrackVideo", "true"],
			["Stream1.MultitrackVideoConfigOverrideEnabled", "true"],
			["Stream1.MultitrackVideoConfigOverride", JSON.stringify({ text: JSON.stringify(multitrack) })],
		]),
	);
	fake.current = "MoQ";
	const client = await connect();
	fake.log = [];
	await client.configure({ destination: { ...RTMP, multitrack } });
	expect(
		fake.log.filter((entry) => entry.type === "SetCurrentProfile").map((entry) => entry.data?.profileName),
	).toEqual(["Untitled", "MoQ"]);
	client.close();
});

test("cleans the multitrack override when switching to MoQ", async () => {
	obs({ plugin: true });
	const client = await connect();
	const multitrack = {
		encoder_configurations: [{ type: "obs_x264", settings: {} }],
		audio_configurations: { live: [{ codec: "aac", settings: {} }] },
		ingest_endpoints: [{ url_template: "rtmps://live.example/app/{stream_key}" }],
	};
	await client.configure({ destination: { ...RTMP, multitrack } });
	fake.log = [];
	await client.configure(MOQ);
	expect(fake.param("Stream1", "EnableMultitrackVideo")).toBe("false");
	expect(fake.param("Stream1", "MultitrackVideoConfigOverrideEnabled")).toBe("false");
	expect(fake.param("Stream1", "MultitrackVideoConfigOverride")).toBeNull();
	expect(
		fake.log.some(
			(entry) =>
				entry.data?.parameterName === "MultitrackVideoConfigOverride" && entry.data.parameterValue === null,
		),
	).toBe(true);
	client.close();
});

test("switching from RTMP to MoQ refreshes the x264 keyframe interval", async () => {
	obs();
	const client = await connect();
	await client.configure({ destination: RTMP, video: { fps: 60 } });
	expect(fake.param("SimpleOutput", "x264Settings")).toContain("keyint=120");
	const configured = await client.configure({ ...MOQ, video: { fps: 30 } });
	expect(fake.param("SimpleOutput", "UseAdvanced")).toBe("true");
	expect(fake.param("SimpleOutput", "x264Settings")).toContain("keyint=60");
	expect(configured.ignored).toEqual([]);
	client.close();
});

test("names the low-latency settings an encoder keeps", async () => {
	const cases: [Config["destination"], string, Ignored[]][] = [
		[MOQ.destination, "nvenc_hevc", []],
		[MOQ.destination, "qsv_av1", []],
		[MOQ.destination, "amd", []],
		[MOQ.destination, "apple_h264", ["lookahead"]],
		[MOQ.destination, "third_party", ["bframes", "lookahead"]],
		[RTMP, "x264", []],
		[RTMP, "nvenc", ["bframes", "keyint", "lookahead"]],
		[WHIP, "x264", []],
		[WHIP, "nvenc", ["keyint", "lookahead"]],
	];
	for (const [destination, encoder, ignored] of cases) {
		restore?.[Symbol.dispose]();
		obs({ plugin: destination.kind === "moq" });
		fake.profiles.set("MoQ", new Map([["SimpleOutput.StreamEncoder", encoder]]));
		const client = await connect();
		const configured = await client.configure({ destination });
		expect(configured).toEqual({ profile: "MoQ", encoder, ignored });
		client.close();
	}
});

test("refuses while an output runs", async () => {
	obs();
	for (const outputName of ["virtualcam_output", "replay_buffer", "simple_stream", "adv_file_output", "custom"]) {
		fake.outputs.push({ outputName, outputActive: true });
	}
	const client = await connect();
	await expect(client.configure(MOQ)).rejects.toThrow(
		"Virtual Camera (virtualcam_output), Replay Buffer (replay_buffer), Stream (simple_stream), Recording (adv_file_output), custom",
	);
	expect(fake.log.map((entry) => entry.type)).not.toContain("CreateProfile");
	client.close();
});

test("a missing plugin only requires an upgrade below its major.minor loader floor", async () => {
	const spec = await Bun.file(new URL("../../plugin/buildspec.json", import.meta.url)).json();
	const [major, minor] = spec.dependencies["obs-studio"].version.split(".").map(Number);
	const floor = `${major}.${minor}`;
	const older = [`${major - 1}.1.0`];
	if (minor > 0) older.push(`${major}.${minor - 1}.0`);
	for (const obsVersion of [...older, `${floor}.0`, `${major}.${minor + 1}.0`, `${major + 1}.0.0`]) {
		restore?.[Symbol.dispose]();
		obs({ plugin: false, obsVersion });
		const client = await connect();
		expect(client.plugin).toBe(false);
		const expected = older.includes(obsVersion)
			? `it needs OBS ${floor} or newer, and this is OBS ${obsVersion}`
			: "install it";
		await expect(client.configure(MOQ)).rejects.toThrow(expected);
		await expect(client.addSource({ url: "https://relay.example" })).rejects.toThrow(expected);
		client.close();
	}
});

test("rejects empty segments before touching OBS but accepts the unnamed broadcast", async () => {
	obs();
	const client = await connect();
	fake.log = [];
	const configure = (broadcast: string) =>
		client.configure({ destination: { kind: "moq", url: "https://relay.example", broadcast } });
	for (const path of ["/leading", "trailing/", "double//slash"]) {
		await expect(configure(path)).rejects.toThrow("empty path segments");
	}
	expect(fake.log).toEqual([]);
	for (const path of ["", "nested/path"]) {
		await configure(path);
		expect(fake.service.settings.key).toBe(path);
	}
	client.close();
});

test("rejects invalid settings before touching OBS", async () => {
	obs();
	const client = await connect();
	fake.log = [];
	const renditions = (renditions: number) => ({ destination: { ...MOQ.destination, renditions } }) as Config;
	await expect(client.configure(renditions(0))).rejects.toThrow(RangeError);
	await expect(client.configure(renditions(1.5))).rejects.toThrow(RangeError);
	// libobs holds 10 video encoders per output.
	await expect(client.configure(renditions(11))).rejects.toThrow(RangeError);
	await expect(client.configure({ ...MOQ, video: { fps: 29.97 } })).rejects.toThrow(RangeError);
	await expect(client.configure({ ...MOQ, audio: { bitrate: -1 } })).rejects.toThrow(RangeError);
	// Values below the floors are kbps, which would stream at a thousandth of the rate.
	await expect(client.configure({ ...MOQ, audio: { bitrate: 128 } })).rejects.toThrow(RangeError);
	await expect(client.configure({ ...MOQ, audio: { bitrate: 5_999 } })).rejects.toThrow(RangeError);
	await expect(client.configure({ ...MOQ, video: { bitrate: 6000 } })).rejects.toThrow(RangeError);
	await expect(client.configure({ ...MOQ, video: { size: { width: 8192, height: 4320 } } })).rejects.toThrow(
		RangeError,
	);
	expect(fake.log).toEqual([]);
	client.close();
});

test("rejects invalid settings synchronously while another configure is pending", async () => {
	obs({ replyLate: () => true });
	const client = await connect();
	const pending = client.configure(MOQ);
	await expect(client.configure({ ...MOQ, video: { fps: 0 } })).rejects.toThrow(RangeError);
	await expect(client.configure({ ...MOQ, audio: { bitrate: 1 } })).rejects.toThrow(RangeError);
	await pending;
	client.close();
});

test("rejects relay and RTMP inputs before touching OBS", async () => {
	obs();
	const client = await connect();
	fake.log = [];
	const badMoq = (url: string, token?: string) =>
		client.configure({
			destination: { kind: "moq", url, broadcast: "live", ...(token === undefined ? {} : { token }) },
		});
	for (const [url, token] of [
		["https://relay.example/?jwt=abc", undefined],
		["http://relay.example", "token"],
		["http://user:pass@relay.example", undefined],
		["ws://user@relay.example", undefined],
		["tcp://user:pass@relay.example:4443", undefined],
		["ftp://relay.example", undefined],
		["https://", undefined],
		["unix:///relay.sock?path=%2Ffoo%3Fbar%3D1%23frag%26jwt%3Dabc", undefined],
		["https://relay.example", ""],
		["https://relay.example", " token"],
	] as [string, string | undefined][]) {
		await expect(badMoq(url, token)).rejects.toThrow(RangeError);
	}
	await expect(
		client.configure({ destination: { kind: "rtmp", server: "https://live.example/app", key: "key" } }),
	).rejects.toThrow("rtmp");
	await expect(
		client.configure({ destination: { kind: "rtmp", server: "rtmp://live.example/app#fragment", key: "key" } }),
	).rejects.toThrow("fragment");
	await expect(client.configure({ ...MOQ, profile: "  " })).rejects.toThrow(RangeError);
	await expect(client.addSource({ url: "https://relay.example", name: "  " })).rejects.toThrow(RangeError);
	await expect(client.addSource({ url: "https://relay.example", broadcast: "a//b" })).rejects.toThrow(RangeError);
	expect(fake.log).toEqual([]);
	client.close();
});

test("refuses an authenticated existing profile and restores the active profile", async () => {
	obs();
	fake.profiles.set("Publish", new Map([["Auth.Type", "rtmp_common"]]));
	const client = await connect();
	fake.log = [];
	await expect(client.configure({ ...MOQ, profile: "Publish" })).rejects.toThrow("connected streaming account");
	expect(fake.current).toBe("Untitled");
	expect(fake.profiles.get("Publish")).toEqual(new Map([["Auth.Type", "rtmp_common"]]));
	expect(fake.log.filter((entry) => entry.type.startsWith("Set")).map((entry) => entry.type)).toEqual([
		"SetCurrentProfile",
		"SetCurrentProfile",
	]);
	client.close();
});

test("creates a separate profile when the active profile has an account", async () => {
	obs();
	fake.profiles.get("Untitled")?.set("Auth.Type", "rtmp_common");
	const client = await connect();
	await expect(client.configure(MOQ)).resolves.toMatchObject({ profile: "MoQ" });
	expect(fake.current).toBe("MoQ");
	client.close();
});

test("targets literal preview scenes and rejects blank scene names", async () => {
	obs();
	const client = await connect();
	await client.addSource({ url: "https://relay.example", scene: { name: "preview" }, name: "Literal preview" });
	expect(created()[0]?.sceneName).toBe("preview");
	fake.log = [];
	await expect(client.addSource({ url: "https://relay.example", scene: { name: " " } })).rejects.toThrow(RangeError);
	for (const scene of ["prevew", ""] as unknown[]) {
		await expect(client.addSource({ url: "https://relay.example", scene: scene as SceneTarget })).rejects.toThrow(
			RangeError,
		);
	}
	expect(fake.log).toEqual([]);
	client.close();
});

test("resets hidden MoQ service settings and blocks stream transitions during configure", async () => {
	obs();
	const client = await connect();
	fake.service = {
		type: "moq_service",
		settings: {
			insecure_tls: true,
			insecure_tls_origin: "https://old.example",
			keylog: true,
			protocol_version: "old",
		},
	};
	const pending = client.configure(MOQ);
	await expect(client.start()).rejects.toThrow("cannot start/stop while configure() is in progress");
	await expect(client.stop()).rejects.toThrow("cannot start/stop while configure() is in progress");
	await pending;
	expect(fake.service.settings).toMatchObject({
		insecure_tls: false,
		insecure_tls_origin: "",
		keylog: false,
		protocol_version: "",
	});
	client.close();
});

test("starts, follows the state, and stops", async () => {
	obs();
	const client = await connect();
	await client.start();
	expect(client.stream.peek()).toBe("live");
	await client.stop();
	expect(client.stream.peek()).toBe("stopped");
	await expect(client.stop()).rejects.toBeInstanceOf(RequestError);
	client.close();
});

test("a start the output abandons rejects", async () => {
	obs({ failStart: "stopped" });
	const client = await connect();
	await expect(client.start()).rejects.toThrow("OBS stopped the stream before it went live");
	client.close();
});

test("a start that stops before OBS replies rejects without an unhandled rejection", async () => {
	obs({ failStart: "stopped", replyLate: (type) => type === "StartStream" });
	const unhandled: unknown[] = [];
	const record = (error: unknown) => unhandled.push(error);
	process.on("unhandledRejection", record);
	try {
		const client = await connect();
		await expect(client.start()).rejects.toThrow("OBS stopped the stream before it went live");
		client.close();
		await clock.advance(Duration.ZERO);
		expect(unhandled).toEqual([]);
	} finally {
		process.off("unhandledRejection", record);
	}
});

test("a start OBS fails without an event rejects at the deadline", async () => {
	obs({ failStart: "silent" });
	const client = await connect();
	const failed = client.start().then(
		() => undefined,
		(error: unknown) => error,
	);
	await clock.advance(Duration.secs(30));
	expect(String(await failed)).toContain("OBS did not go live within 30 s");
	expect(client.stream.peek()).toBe("stopped");

	// An output capturing ahead of its connection, as a stream delay does, waits for the event.
	let settled = false;
	const delayed = client.start().finally(() => {
		settled = true;
	});
	await clock.advance(Duration.ZERO);
	fake.streaming = true;
	await clock.advance(Duration.secs(60));
	expect(settled).toBe(false);
	fake.stream("STARTED", true);
	await delayed;
	expect(client.stream.peek()).toBe("live");
	client.close();
});

test("polls stats only while live", async () => {
	obs();
	const client = await connect();
	fake.bytes = 1000;
	fake.frames = 30;
	fake.skipped = 5;
	await client.start();
	await clock.advance(Duration.ZERO);
	expect(client.stats.peek()).toEqual({
		bytes: 1000,
		congestion: 0.25,
		frames: { total: 30, dropped: 2, skipped: 0 },
	});
	// Absent, not `undefined`, so `"bitrate" in stats` narrows it to a number.
	expect(Object.hasOwn(client.stats.peek() ?? {}, "bitrate")).toBe(false);

	fake.bytes = 2000;
	fake.skipped = 7;
	await clock.advance(Duration.secs(1));
	expect(client.stats.peek()).toMatchObject({ bytes: 2000, bitrate: 8000, frames: { skipped: 2 } });

	// Skipped frames still count from going live through a reconnect.
	fake.stream("RECONNECTING", true);
	await clock.advance(Duration.secs(1));
	expect(client.stats.peek()?.frames.skipped).toBe(2);
	fake.stream("RECONNECTED", true);
	await clock.advance(Duration.secs(1));
	expect(client.stats.peek()?.frames.skipped).toBe(2);

	// The count restarts when OBS reconnects the output; that sample has no rate.
	fake.bytes = 100;
	await clock.advance(Duration.secs(1));
	expect(client.stats.peek()?.bitrate).toBeUndefined();

	await client.stop();
	await clock.advance(Duration.ZERO);
	expect(client.stats.peek()).toBeUndefined();
	const polls = fake.log.filter((entry) => entry.type === "GetStats").length;
	await clock.advance(Duration.secs(5));
	expect(fake.log.filter((entry) => entry.type === "GetStats").length).toBe(polls);
	client.close();
});

test.each(["GetStreamStatus", "GetStats"])("stats recover after a failed %s request", async (failed) => {
	const server = obs();
	const client = await connect();
	try {
		server.bytes = 1000;
		await client.start();
		await clock.advance(Duration.ZERO);
		expect(client.stats.peek()?.bytes).toBe(1000);

		const handle = server.handle.bind(server);
		server.handle = (type, data) => {
			if (type === failed) throw [500, "sample unavailable"];
			return handle(type, data);
		};
		await clock.advance(Duration.secs(1));
		expect(client.stats.peek()).toBeUndefined();

		server.handle = handle;
		server.bytes = 3000;
		await clock.advance(Duration.secs(1));
		expect(client.stats.peek()?.bytes).toBe(3000);
		expect(Object.hasOwn(client.stats.peek() ?? {}, "bitrate")).toBe(false);

		server.bytes = 4000;
		await clock.advance(Duration.secs(1));
		expect(client.stats.peek()?.bitrate).toBe(8000);
	} finally {
		client.close();
	}
});

test("configure rejects insecure or conflicting bearer tokens before changing OBS", async () => {
	obs();
	const client = await connect();
	const before = fake.log.length;
	for (const url of [
		"http://relay",
		"WS://relay",
		"tcp://relay",
		"https://relay/?%6awt=old",
		"https://relay/?jwt=",
		"unix:///relay?path=%2F%3Fjwt%3Dold",
	]) {
		await expect(
			client.configure({ destination: { kind: "moq", url, broadcast: "live", token: "token" } }),
		).rejects.toThrow(url.includes("?") ? "remove the jwt parameter" : "secure relay URL");
	}
	expect(fake.log.length).toBe(before);
	client.close();
});

test("an empty URL credential conflicts with a separate token", async () => {
	obs();
	const client = await connect();
	for (const url of ["https://relay.example/?jwt=", "unix:///relay?path=%2F%3Fa%3Db%23c%26jwt%3D"]) {
		await expect(client.addSource({ url, broadcast: "guest", token: "token" })).rejects.toThrow(
			"remove the jwt parameter",
		);
	}
	expect(fake.log.some((entry) => entry.type === "CreateInput")).toBe(false);
	client.close();
});

test("an older plugin cannot create an authenticated source", async () => {
	obs({ sourceToken: false });
	const client = await connect();
	await expect(
		client.addSource({ url: "https://relay.example", broadcast: "guest", token: "token" }),
	).rejects.toThrow("Update the MoQ Source plugin");
	expect(fake.log.some((entry) => entry.type === "CreateInput")).toBe(false);
	client.close();
});

function created() {
	return fake.log.filter((entry) => entry.type === "CreateInput").map((entry) => entry.data);
}

const guest = {
	kind: "browser",
	page: "https://moq.watch",
	url: "https://cdn.kixel.ai/my-project",
	broadcast: "live/guest.hang",
} as const;

test("stock OBS stages a Browser Source hidden with mixer audio and shuts it down when hidden", async () => {
	obs({ plugin: false });
	const client = await connect();
	await client.addSource(guest);
	expect(created()).toEqual([
		{
			sceneName: "Scene",
			inputName: "MoQ live/guest.hang",
			inputKind: "browser_source",
			inputSettings: {
				url: "https://moq.watch/my-project/live/guest.hang?obs=1&relay=https%3A%2F%2Fcdn.kixel.ai",
				width: 1920,
				height: 1080,
				reroute_audio: true,
				shutdown: true,
			},
			sceneItemEnabled: false,
		},
	]);
	await expect(client.addSource({ kind: "moq", url: guest.url })).rejects.toThrow("MoQ plugin");
	client.close();
});

const PROBE = "MoQ browser check (temporary)";

function requests(type: string) {
	return fake.log.filter((entry) => entry.type === type);
}

// The guest is saved, and nothing the check made is.
function expectOnlyGuest() {
	expect([...fake.inputs.keys()]).toEqual(["MoQ live/guest.hang"]);
	expect([...(fake.sceneItems.get("Scene")?.keys() ?? [])]).toEqual(["MoQ live/guest.hang"]);
}

test("a stuck macOS browser engine rejects but keeps the guest, which plays after a restart", async () => {
	obs({ plugin: false, platform: "macos" });
	const client = await connect();
	const error = await clock.drive(client.addSource(guest).catch((error: unknown) => error));
	if (!(error instanceof BrowserStallError)) throw new Error(`expected a BrowserStallError, got ${String(error)}`);
	expect(error.source).toBe("MoQ live/guest.hang");
	expect(error.message).toContain("quit and reopen OBS");
	expectOnlyGuest();

	// The engine stays stuck until OBS restarts, so later guests are kept and rejected without another check.
	const checks = requests("GetSourceScreenshot").length;
	await expect(client.addSource({ ...guest, name: "Second" })).rejects.toThrow('"Second" was added');
	expect(requests("GetSourceScreenshot")).toHaveLength(checks);
	expect(fake.inputs.has("Second")).toBe(true);

	fake.restart();
	const restarted = await connect();
	await clock.drive(restarted.addSource({ ...guest, upsert: true }));
	expect([...fake.inputs.keys()]).toEqual(["MoQ live/guest.hang", "Second"]);
	restarted.close();
});

test("a running macOS browser engine is checked once, outside the canvas of the program scene", async () => {
	obs({ plugin: false, platform: "macos" });
	fake.engine = "running";
	const client = await connect();
	await client.addSource({ ...guest, scene: { name: "Backstage" } });
	expect([...fake.inputs.keys()]).toEqual(["MoQ live/guest.hang"]);
	expect(created()[1]).toMatchObject({ sceneUuid: "Untitled/Scene", inputName: PROBE, sceneItemEnabled: false });
	// It moves away before it is enabled.
	const order = fake.log.map((entry) => entry.type).filter((type) => type.startsWith("SetSceneItem"));
	expect(order).toEqual(["SetSceneItemTransform", "SetSceneItemEnabled"]);
	expect(requests("SetSceneItemTransform")[0].data?.sceneItemTransform).toEqual({
		positionX: -90000,
		positionY: -90000,
	});
	await client.addSource({ ...guest, name: "Second" });
	expect(created()).toHaveLength(3);
	client.close();
});

test("Studio Mode is checked in the preview scene, which is off air", async () => {
	obs({ plugin: false, platform: "macos" });
	fake.engine = "running";
	fake.studioMode = true;
	const client = await connect();
	await client.addSource({ ...guest, scene: "program" });
	expect(created().map((data) => data?.sceneName ?? data?.sceneUuid)).toEqual(["Scene", "Untitled/Preview"]);
	expectOnlyGuest();
	await client.addSource({ ...guest, name: "Second" });
	expect(created()).toHaveLength(3);
	client.close();
});

test("a macOS browser engine that starts slowly passes", async () => {
	obs({ plugin: false, platform: "macos" });
	fake.engine = "stuck";
	const client = await connect();
	const added = client.addSource(guest);
	await clock.advance(Duration.secs(4));
	expect(fake.inputs.has(PROBE)).toBe(true);
	fake.engine = "running";
	await clock.drive(added);
	expectOnlyGuest();
	client.close();
});

test("a macOS guest added while any output runs leaves the scene alone and is checked later", async () => {
	obs({ plugin: false, platform: "macos" });
	// One without an event of its own, as a plugin adds.
	const output = { outputName: "plugin_output", outputActive: true };
	fake.outputs.push(output);
	const client = await connect();
	await client.addSource(guest);
	expect(created()).toHaveLength(1);
	expectOnlyGuest();

	output.outputActive = false;
	const error = await clock.drive(client.addSource({ ...guest, upsert: true }).catch((error: unknown) => error));
	expect(error).toBeInstanceOf(BrowserStallError);
	expectOnlyGuest();
	client.close();
});

const INTERRUPTIONS: [string, () => void, () => void][] = [
	["the stream starts", () => fake.stream("STARTING", false), () => {}],
	[
		"recording starts",
		() => fake.emit("RecordStateChanged", { outputActive: false, outputState: "OBS_WEBSOCKET_OUTPUT_STARTING" }),
		() => {},
	],
	[
		"the replay buffer starts",
		() =>
			fake.emit("ReplayBufferStateChanged", { outputActive: true, outputState: "OBS_WEBSOCKET_OUTPUT_STARTED" }),
		() => {},
	],
	[
		"the virtual camera starts",
		() => fake.emit("VirtualcamStateChanged", { outputActive: true, outputState: "OBS_WEBSOCKET_OUTPUT_STARTED" }),
		() => {},
	],
	[
		"an output without an event starts",
		() => fake.outputs.push({ outputName: "plugin_output", outputActive: true }),
		() => fake.outputs.pop(),
	],
	[
		"the program scene changes",
		() => {
			fake.programScene = "Other";
			fake.emit("CurrentProgramSceneChanged", { sceneName: "Other" });
		},
		() => {
			fake.programScene = "Scene";
		},
	],
	[
		"Studio Mode turns on",
		() => {
			fake.studioMode = true;
			fake.emit("StudioModeStateChanged", { studioModeEnabled: true });
		},
		() => {
			fake.studioMode = false;
		},
	],
	[
		"the user hides the page",
		() => {
			const item = fake.sceneItems.get("Scene")?.get(PROBE);
			if (item) item.enabled = false;
		},
		() => {},
	],
	[
		"the user removes the page",
		() => {
			fake.inputs.delete(PROBE);
			fake.sceneItems.get("Scene")?.delete(PROBE);
		},
		() => {},
	],
];

test.each(INTERRUPTIONS)("a macOS check ends without a verdict when %s", async (_, interrupt, undo) => {
	obs({ plugin: false, platform: "macos" });
	const client = await connect();
	const added = client.addSource(guest);
	await clock.advance(Duration.secs(4));
	expect(fake.inputs.has(PROBE)).toBe(true);
	interrupt();
	// Within one poll, well before the deadline.
	await clock.advance(Duration.millis(100));
	await added;
	expectOnlyGuest();

	// Nothing was learned, so the next call checks again.
	undo();
	const error = await clock.drive(client.addSource({ ...guest, upsert: true }).catch((error: unknown) => error));
	expect(error).toBeInstanceOf(BrowserStallError);
	expectOnlyGuest();
	client.close();
});

test("going live while the page is being placed never enables it", async () => {
	obs({
		plugin: false,
		platform: "macos",
		beforeRequest: (type) => {
			if (type === "SetSceneItemTransform") fake.stream("STARTING", false);
			return undefined;
		},
	});
	const client = await connect();
	await client.addSource(guest);
	expect(requests("SetSceneItemEnabled")).toHaveLength(0);
	expectOnlyGuest();
	client.close();
});

test("switching scene collections during a macOS check leaves the new collection alone", async () => {
	obs({ plugin: false, platform: "macos" });
	const client = await connect();
	const added = client.addSource(guest);
	await clock.advance(Duration.secs(1));
	const id = fake.sceneItems.get("Scene")?.get(PROBE)?.id ?? 0;
	// A scene of the same name, with an item of the same id.
	const theirs = new Map([["Scene", new Map([["Camera", { id, enabled: true, x: 0, y: 0 }]])]]);
	fake.switchCollection("Theirs", theirs);
	await added;
	await new Promise((resolve) => setImmediate(resolve));
	expect(fake.collection).toBe("Theirs");
	expect([...(fake.sceneItems.get("Scene")?.keys() ?? [])]).toEqual(["Camera"]);
	client.close();
	expect([...(fake.sceneItems.get("Scene")?.keys() ?? [])]).toEqual(["Camera"]);
});

test("OBS without scene UUIDs is checked by scene name", async () => {
	obs({ plugin: false, platform: "macos", sceneUuids: false });
	const client = await connect();
	const error = await clock.drive(client.addSource(guest).catch((error: unknown) => error));
	expect(error).toBeInstanceOf(BrowserStallError);
	expect(created()[1]?.sceneName).toBe("Scene");
	expectOnlyGuest();
	client.close();
});

test("concurrent macOS guests share one check", async () => {
	obs({ plugin: false, platform: "macos" });
	const client = await connect();
	const results = await clock.drive(
		Promise.allSettled(["A", "B", "C"].map((name) => client.addSource({ ...guest, name }))),
	);
	expect(results.map((result) => result.status === "rejected" && result.reason.source)).toEqual(["A", "B", "C"]);
	expect(created().filter((data) => data?.inputName === PROBE)).toHaveLength(1);
	expect([...fake.inputs.keys()]).toEqual(["A", "B", "C"]);
	client.close();
});

test("a second macOS connection takes over the check and neither leaves anything", async () => {
	obs({ plugin: false, platform: "macos" });
	const [first, second] = [await connect(), await connect()];
	const replaced = first.addSource({ ...guest, name: "A" });
	await clock.advance(Duration.secs(1));
	const error = await clock.drive(second.addSource({ ...guest, name: "B" }).catch((error: unknown) => error));
	await replaced;
	expect(error).toBeInstanceOf(BrowserStallError);
	expect([...fake.inputs.keys()]).toEqual(["A", "B"]);
	first.close();
	second.close();
});

test("a check dropped with the connection surfaces the loss, and the next one clears its leftover", async () => {
	obs({ plugin: false, platform: "macos" });
	const client = await connect();
	const dropped = client.addSource(guest).catch((error: unknown) => error);
	await clock.advance(Duration.secs(1));
	fake.restart();
	const error = await clock.drive(dropped);
	expect(error).not.toBeInstanceOf(BrowserStallError);
	expect(String(error)).toContain("OBS closed the connection");
	expect(fake.inputs.has(PROBE)).toBe(true);

	// Even from a scene that is no longer showing.
	fake.programScene = "Other";
	const next = await connect();
	await clock.drive(next.addSource({ ...guest, name: "Second" }));
	expect([...fake.inputs.keys()]).toEqual(["MoQ live/guest.hang", "Second"]);
	next.close();
});

test("closing the connection ends a check at once and removes its page", async () => {
	obs({ plugin: false, platform: "macos" });
	const client = await connect();
	const added = client.addSource(guest).catch((error: unknown) => error);
	await clock.advance(Duration.secs(1));
	expect(fake.inputs.has(PROBE)).toBe(true);
	client.close();
	expect(String(await added)).toContain("the OBS connection is closed");
	expectOnlyGuest();
});

test.each(["GetOutputList", "SetSceneItemTransform", "SetSceneItemEnabled", "GetSourceScreenshot", "GetSourceActive"])(
	"a failed %s during the check surfaces as itself, cleans up and is retried",
	async (failed) => {
		const server = obs({ plugin: false, platform: "macos" });
		const client = await connect();
		const handle = server.handle.bind(server);
		server.handle = (type, data) => {
			if (type === failed) throw [702, "failed"];
			return handle(type, data);
		};
		const error = await client.addSource(guest).catch((error: unknown) => error);
		expect(error).toBeInstanceOf(RequestError);
		expect(error).toMatchObject({ request: failed, code: 702 });
		expectOnlyGuest();

		server.handle = handle;
		server.engine = "running";
		await clock.drive(client.addSource({ ...guest, upsert: true }));
		expectOnlyGuest();
		client.close();
	},
);

test("a user's source with the check's name is left alone", async () => {
	obs({ plugin: false, platform: "macos" });
	const theirs = { inputKind: "browser_source", settings: { url: "https://example.com" } };
	fake.inputs.set(PROBE, theirs);
	fake.engine = "running";
	const client = await connect();
	await expect(client.addSource(guest)).rejects.toThrow("rename the OBS source");
	expect(fake.inputs.get(PROBE)).toEqual(theirs);
	expect(requests("RemoveSceneItem")).toHaveLength(0);
	client.close();
});

test("only macOS Browser Sources are checked", async () => {
	for (const platform of ["windows", "ubuntu", "macos"]) {
		restore?.[Symbol.dispose]();
		obs({ platform });
		const client = await connect();
		await client.addSource({ url: "https://relay.example", broadcast: "native" });
		if (platform !== "macos") await client.addSource(guest);
		expect(requests("GetSourceScreenshot")).toHaveLength(0);
		expect(requests("GetOutputList")).toHaveLength(0);
		expect(fake.inputs.has(PROBE)).toBe(false);
		client.close();
	}
});

test("browser upsert replaces the settings including the fragment, preserving visibility", async () => {
	obs({ plugin: false });
	const client = await connect();
	const source = {
		...guest,
		page: new URL("https://watch.example:8443/"),
		url: new URL("https://relay.example.com/a/prefix/my%2Dproject///"),
		broadcast: "live/café+cam",
	};
	await client.addSource({
		...source,
		token: "secret+&=#",
		width: 8,
		height: 4096,
		rerouteAudio: false,
		shutdown: false,
		enabled: true,
	});
	const name = "MoQ live/café+cam";
	const url =
		"https://watch.example:8443/my-project/live/caf%C3%A9%2Bcam?obs=1&relay=https%3A%2F%2Frelay.example.com%2Fa%2Fprefix";
	expect(fake.inputs.get(name)?.settings).toEqual({
		url: `${url}#jwt=secret%2B%26%3D%23`,
		width: 8,
		height: 4096,
		reroute_audio: false,
		shutdown: false,
	});
	await client.addSource({ ...source, upsert: true });
	expect(fake.inputs.get(name)?.settings.url).toBe(url);
	expect(fake.sceneItems.get("Scene")?.get(name)?.enabled).toBe(true);
	expect(fake.log.some((entry) => entry.type === "GetInputDefaultSettings")).toBe(false);
	client.close();
});

test("browser pages and unauthenticated relays allow HTTP on loopback", async () => {
	obs({ plugin: false });
	const client = await connect();
	for (const host of ["localhost", "127.0.0.1", "[::1]"]) {
		const page = `http://${host}:8080`;
		const relay = `http://${host}:4443`;
		await client.addSource({ ...guest, name: host, page, url: `${relay}/anon` });
		expect(fake.inputs.get(host)?.settings.url).toBe(
			`${page}/anon/live/guest.hang?obs=1&relay=${encodeURIComponent(relay)}`,
		);
	}
	client.close();
});

test("rejects invalid Browser Source settings before any OBS request", async () => {
	obs({ plugin: false });
	const client = await connect();
	fake.log = [];
	// @ts-expect-error Browser Sources require the caller to choose a page.
	await expect(client.addSource({ kind: "browser", url: guest.url, broadcast: guest.broadcast })).rejects.toThrow(
		RangeError,
	);
	// @ts-expect-error A project alone cannot identify a broadcast.
	await expect(client.addSource({ kind: "browser", page: guest.page, url: guest.url })).rejects.toThrow(RangeError);
	for (const page of [
		"",
		"watch.example",
		"http://watch.example",
		"wss://watch.example",
		"https://user:pass@watch.example",
		"https://@watch.example",
		"https:watch.example",
		"https://watch.example/path",
		"https://watch.example?x=1",
		"https://watch.example#jwt=bad",
		"https://watch.example?",
		" https://watch.example",
		"https://watch.example ",
		"https://wat\nch.example",
	]) {
		await expect(client.addSource({ ...guest, page })).rejects.toThrow(RangeError);
	}
	for (const url of [
		...["ws", "wss", "tls", "tcp", "unix", "moqt", "moql", "http"].map(
			(scheme) => `${scheme}://relay.example:443/project`,
		),
		"https://relay.example",
		"https://relay.example///",
		"https://relay.example//project",
		"https://relay.example/a//project",
		"https://relay.example/%ff",
		"https://user@relay.example/project",
		`${guest.url}?jwt=bad`,
		`${guest.url}?x=bad`,
		`${guest.url}#bad`,
		`${guest.url}#`,
		` ${guest.url}`,
		`${guest.url} `,
		`${guest.url}/a b`,
	]) {
		await expect(client.addSource({ ...guest, url })).rejects.toThrow(RangeError);
	}
	for (const broadcast of ["", " ", "live/bad name", "/guest", "live/", "a//b", "a/../b", "."]) {
		await expect(client.addSource({ ...guest, broadcast })).rejects.toThrow(RangeError);
	}
	for (const token of ["", " ", " token", "token "]) {
		await expect(client.addSource({ ...guest, token })).rejects.toThrow(RangeError);
	}
	await expect(client.addSource({ ...guest, url: "http://localhost/anon", token: "secret" })).rejects.toThrow(
		RangeError,
	);
	for (const size of [7, 4097, 20.5, Number.NaN]) {
		await expect(client.addSource({ ...guest, width: size })).rejects.toThrow(RangeError);
		await expect(client.addSource({ ...guest, height: size })).rejects.toThrow(RangeError);
	}
	expect(fake.log).toEqual([]);
	client.close();
});

test("OBS without CEF reports the missing Browser Source before touching the scene", async () => {
	obs({ browser: false });
	const client = await connect();
	fake.log = [];
	await expect(client.addSource(guest)).rejects.toThrow("browser_source");
	expect(fake.log).toEqual([]);
	client.close();
});

test("browser upsert refuses to replace native MoQ and other inputs", async () => {
	obs();
	const client = await connect();
	for (const inputKind of ["moq_source", "v4l2_input"]) {
		fake.inputs.set("Guest", { inputKind, settings: {} });
		await expect(client.addSource({ ...guest, name: "Guest", upsert: true })).rejects.toThrow("non-Browser");
	}
	expect(fake.log.some((entry) => entry.type === "SetInputSettings")).toBe(false);
	client.close();
});

test("stages a MoQ Source off-air in the program scene", async () => {
	obs();
	const client = await connect();
	await client.addSource({ url: "https://relay.example", broadcast: "bbb.hang" });
	await client.addSource({
		url: new URL("https://relay.example"),
		broadcast: "x",
		token: "secret",
		name: "Guest",
		scene: { name: "Other" },
		enabled: true,
	});
	expect(created()).toEqual([
		{
			sceneName: "Scene",
			inputName: "MoQ bbb.hang",
			inputKind: "moq_source",
			inputSettings: { url: "https://relay.example", broadcast: "bbb.hang", bearer_token: "" },
			sceneItemEnabled: false,
		},
		{
			sceneName: "Other",
			inputName: "Guest",
			inputKind: "moq_source",
			inputSettings: { url: "https://relay.example/", broadcast: "x", bearer_token: "secret" },
			sceneItemEnabled: true,
		},
	]);
	client.close();
});

test("duplicates require opt-in and a MoQ upsert replaces settings while preserving visibility by default", async () => {
	obs();
	const client = await connect();
	const source = { url: "https://relay.example", name: "Guest" };
	await client.addSource({ ...source, broadcast: "old", token: "secret", enabled: true });
	await expect(client.addSource(source)).rejects.toThrow("code 601");
	expect(fake.inputs.get("Guest")?.settings.bearer_token).toBe("secret");
	await client.addSource({ ...source, broadcast: "new", upsert: true });
	expect(fake.inputs.get("Guest")?.settings).toEqual({ url: source.url, broadcast: "new", bearer_token: "" });
	expect(fake.sceneItems.get("Scene")?.get("Guest")?.enabled).toBe(true);
	await client.addSource({ ...source, upsert: true, enabled: false });
	expect(fake.sceneItems.get("Scene")?.get("Guest")?.enabled).toBe(false);
	client.close();
});

test("upsert attaches the shared source to the resolved scene with its own visibility", async () => {
	obs();
	const client = await connect();
	const source = { url: "https://relay.example", broadcast: "guest", upsert: true };
	await client.addSource({ ...source, enabled: true });
	fake.studioMode = true;
	await client.addSource(source);
	expect(fake.sceneItems.get("Preview")?.get("MoQ guest")?.enabled).toBe(false);
	expect(fake.sceneItems.get("Scene")?.get("MoQ guest")?.enabled).toBe(true);
	expect(fake.inputs.size).toBe(1);
	client.close();
});

test("upsert refuses to overwrite a non-MoQ input", async () => {
	obs();
	const camera = { inputKind: "v4l2_input", settings: { device: "cam" } };
	fake.inputs.set("Camera", camera);
	const client = await connect();
	await expect(client.addSource({ url: "https://relay.example", name: "Camera", upsert: true })).rejects.toThrow(
		"non-MoQ",
	);
	expect(camera.settings).toEqual({ device: "cam" });
	expect(fake.log.some((entry) => entry.type === "SetInputSettings")).toBe(false);
	client.close();
});

test("resolves the target scene from Studio Mode", async () => {
	const url = "https://relay.example";
	obs();
	const client = await connect();
	for (const studioMode of [false, true]) {
		fake.studioMode = studioMode;
		for (const scene of [undefined, "program", "preview", { name: "Other" }] as (SceneTarget | undefined)[]) {
			fake.log = [];
			const added = client.addSource({ url, broadcast: "b", scene, name: `Scene test ${studioMode}-${scene}` });
			if (scene === "preview" && !studioMode) {
				await expect(added).rejects.toThrow("Turn on Studio Mode");
				expect(created()).toEqual([]);
				continue;
			}
			await added;
			const expected =
				typeof scene === "object" ? "Other" : scene === "program" || !studioMode ? "Scene" : "Preview";
			expect([studioMode, scene, created()[0]?.sceneName]).toEqual([studioMode, scene, expected]);
		}
	}
	client.close();
});

test("falls back to program when Studio Mode turns off mid-request, unless preview was asked", async () => {
	obs();
	const client = await connect();
	const handle = fake.handle.bind(fake);
	fake.handle = (type, data) => {
		const response = handle(type, data);
		if (type === "GetStudioModeEnabled") fake.studioMode = false;
		return response;
	};
	fake.studioMode = true;
	await client.addSource({ url: "https://relay.example", broadcast: "b" });
	expect(created()[0]?.sceneName).toBe("Scene");
	fake.log = [];
	fake.studioMode = true;
	await expect(client.addSource({ url: "https://relay.example", broadcast: "b", scene: "preview" })).rejects.toThrow(
		"code 506",
	);
	expect(created()).toEqual([]);
	client.close();
});

test("rejects a URL it cannot parse before touching OBS", async () => {
	obs();
	const client = await connect();
	await expect(client.addSource({ url: "relay.example", broadcast: "b" })).rejects.toThrow(RangeError);
	await expect(client.addSource({ url: "relay.example" })).rejects.toThrow(RangeError);
	expect(created()).toEqual([]);
	client.close();
});

test("names a source without a broadcast after the relay host alone", async () => {
	obs();
	const client = await connect();
	await client.addSource({ url: "https://user:pass@relay.example:4443/secret/path?foo=abc%23frag" });
	await client.addSource({ url: "https://relay.example/anon", broadcast: "" });
	await client.addSource({ url: "unix:///run/relay.sock?path=%2Fsecret%3Ffoo%3Dabc" });
	expect(created()).toMatchObject([
		{ inputName: "MoQ relay.example:4443", inputSettings: { broadcast: "" } },
		{ inputName: "MoQ relay.example", inputSettings: { broadcast: "" } },
		{ inputName: "MoQ", inputSettings: { broadcast: "" } },
	]);
	client.close();
});

test("closes with an error when OBS goes away", async () => {
	obs();
	const client = await connect();
	fake.quit();
	const error = await client.closed;
	expect(error?.message).toContain("OBS closed the connection (code 1001)");
	await expect(client.start()).rejects.toThrow("code 1001");
});

test("closes with an error on a malformed message", async () => {
	obs();
	const client = await connect();
	fake.sockets[0]?.raw("not json");
	expect((await client.closed)?.message).toBe("OBS sent a malformed message");
});

// Invalid calls return an already-rejected promise, even when a configure would have to queue.
async function invalid(call: Promise<unknown>) {
	let error: unknown;
	void call.catch((reason) => {
		error = reason;
	});
	await Promise.resolve();
	expect(error).toBeInstanceOf(RangeError);
	expect(fake.log).toHaveLength(0);
}

const whitespace = fc.constantFrom(" ", "\t", "\n", "\u00a0", "\u3000");
const segment = fc.stringMatching(/^[a-z0-9]+$/);
const jwtKey = fc
	.tuple(
		...[..."jwt"].map((letter) =>
			fc.constantFrom(
				letter,
				letter.toUpperCase(),
				`%${letter.charCodeAt(0).toString(16)}`,
				`%${letter.toUpperCase().charCodeAt(0).toString(16)}`,
			),
		),
	)
	.map((letters) => letters.join(""));

function malformedEndpoints(host: string, part: string, space: string, payload: string) {
	return [
		`${host}/${part}${space}x`,
		`${host}/${part}\\x`,
		`@${host}/${part}`,
		`:@${host}/${part}`,
		`${host}/${part}#${payload}`,
		`${host}/${part}\u0085x`,
	];
}

test("generated invalid endpoints, paths and credentials reject before any RPC", async () => {
	obs();
	const client = await connect();
	fake.log = [];
	await fc.assert(
		fc.asyncProperty(
			fc.domain(),
			segment,
			jwtKey,
			whitespace,
			fc.string(),
			fc.constantFrom("http", "ws", "tcp"),
			async (host, part, jwt, space, value, clear) => {
				const payload = encodeURIComponent(value);
				const query = `a=1&${jwt}=${payload}`;
				const relay = `https://${host}`;
				const reject = async (url: string, broadcast = part, token?: string) => {
					await invalid(client.configure({ destination: { kind: "moq", url, broadcast, token } }));
					await invalid(client.addSource({ url, broadcast, token }));
				};
				const rejectWhip = async (url: string, token?: string) => {
					await invalid(
						client.configure({
							destination: { kind: "whip", url, ...(token === undefined ? {} : { token }) },
						}),
					);
				};
				for (const url of [
					...malformedEndpoints(host, part, space, payload).map((endpoint) => `https://${endpoint}`),
					`${relay}?${query}`,
					`${relay}?j%09wt=${payload}`,
					`unix:///socket?path=ok&path=${encodeURIComponent(`/app?${query}`)}`,
					`${clear}://${part}:pass@${host}:4443`,
					`x${part}://${host}`,
					`moqt:///${part}`,
					`tcp://${host}`,
					`tls://${host}`,
					`unix://${host}`,
				])
					await reject(url);
				for (const url of [`${clear}://${host}:4443`, `${relay}#${payload}`, `${relay}${space}${part}`])
					await rejectWhip(url);
				for (const token of ["", space, space + part, part + space]) await rejectWhip(relay, token);
				await rejectWhip(`http://${host}:8080`, part);
				await reject(`${clear}://${host}:4443`, part, part);
				for (const path of [`/${part}`, `${part}/`, `${part}//${part}`, `${part}${space}${part}`, space]) {
					await reject(relay, path);
					await invalid(client.addSource({ ...guest, broadcast: path }));
				}
				for (const token of ["", space, space + part, part + space]) await reject(relay, part, token);
				for (const server of [
					...malformedEndpoints(host, part, space, payload).map((endpoint) => `rtmps://${endpoint}`),
					`rtmp:///${part}`,
					`rtmp://${part}@${host}/app`,
					`rtmp://:pass@${host}/app`,
					`rtmps://${host}//${part}`,
					relay,
				]) {
					await invalid(client.configure({ destination: { kind: "rtmp", key: part, server } }));
				}
			},
		),
		{ seed: 4455 },
	);
	client.close();
});

test("generated out-of-range numbers and untyped scene targets fail closed", async () => {
	obs();
	const client = await connect();
	fake.log = [];
	const number = fc.oneof(
		fc.integer(),
		fc.double(),
		fc.constantFrom(NaN, Infinity, -Infinity, 0, 1.5, 7, 4097, 5999, 9999),
	);
	const scene = fc
		.oneof(
			fc.anything(),
			fc.record({ name: fc.anything() }),
			whitespace.map((name) => ({ name })),
		)
		.filter(
			(value) =>
				value !== undefined &&
				value !== "program" &&
				value !== "preview" &&
				!(
					value &&
					typeof value === "object" &&
					!Array.isArray(value) &&
					"name" in value &&
					typeof value.name === "string" &&
					value.name.trim()
				),
		);
	await fc.assert(
		fc.asyncProperty(number, scene, async (n, scene) => {
			if (!Number.isInteger(n) || n < 1) await invalid(client.configure({ ...MOQ, video: { fps: n } }));
			if (!Number.isInteger(n) || n < 1 || n > 10)
				await invalid(
					client.configure({
						destination: { kind: "moq", url: guest.url, broadcast: "live", renditions: n },
					}),
				);
			if (!Number.isFinite(n) || n < 10000) await invalid(client.configure({ ...MOQ, video: { bitrate: n } }));
			if (!Number.isFinite(n) || n < 6000) await invalid(client.configure({ ...MOQ, audio: { bitrate: n } }));
			if (!Number.isInteger(n) || n < 8 || n > 4096) {
				for (const size of [
					{ width: n, height: 720 },
					{ width: 1280, height: n },
				]) {
					await invalid(client.configure({ ...MOQ, video: { size } }));
					await invalid(client.addSource({ ...guest, ...size }));
				}
			}
			await invalid(client.addSource({ url: guest.url, token: "secret", scene: scene as SceneTarget }));
		}),
		{ seed: 506 },
	);
	client.close();
});

test("generated default source names use only the public host or broadcast", async () => {
	obs();
	const client = await connect();
	await fc.assert(
		fc.asyncProperty(fc.domain(), segment, fc.string(), fc.boolean(), async (host, part, value, object) => {
			const url = new URL(`https://user:password@${host}:4443/private?key=${encodeURIComponent(value)}`);
			const token = `secret-${part}`;
			for (const broadcast of [undefined, "", `live/${part}`]) {
				fake.log = [];
				await client.addSource({ url: object ? url : url.href, broadcast, token, upsert: true });
				expect(fake.log.find((request) => request.type === "CreateInput")?.data?.inputName).toBe(
					`MoQ ${broadcast || url.host}`,
				);
			}
		}),
		{ seed: 601 },
	);
	client.close();
});

// One running and one queued configure distinguish idle, busy and the handoff. Stream
// waiters for the same event settle together, so represent each kind by one waiter.
type Lifecycle = {
	configuring: number;
	stream: StreamState;
	start: boolean;
	stop: boolean;
	closed: boolean;
};

const initial: Lifecycle = { configuring: 0, stream: "stopped", start: false, stop: false, closed: false };
const events = {
	STARTING: "starting",
	STARTED: "live",
	RECONNECTING: "reconnecting",
	RECONNECTED: "live",
	STOPPING: "stopping",
	STOPPED: "stopped",
} as const;
type Action = keyof typeof events | "configure" | "reply" | "fail" | "start" | "stop" | "close";

function step(state: Lifecycle, action: Action): Lifecycle {
	if (state.closed) return state;
	switch (action) {
		case "configure":
			return { ...state, configuring: state.configuring + 1 };
		case "reply":
		case "fail":
			return { ...state, configuring: state.configuring - 1 };
		case "start":
		case "stop":
			return state.configuring ? state : { ...state, [action]: true };
		case "close":
			return { ...initial, stream: state.stream, closed: true };
		default:
			return {
				...state,
				stream: events[action],
				start: state.start && action !== "STARTED" && action !== "STOPPED",
				stop: state.stop && action !== "STOPPED",
			};
	}
}

async function checkClosed(client: Obs, server: FakeObs, socket: EventTarget) {
	client.close();
	client.close();
	await client.closed;
	expect(server.sockets).toHaveLength(0);
	for (const type of ["open", "message", "close", "error"]) expect(getEventListeners(socket, type)).toHaveLength(0);
	// A sentinel after the longest SDK deadline (start) must be the very next timer.
	const before = clock.now();
	const sentinel = sleep(Duration.secs(31));
	expect((await clock.fire()).since(before).asSecs()).toBe(31);
	await sentinel;
	// A leaked configuring count masks the closed-session error.
	await expect(client.start()).rejects.toThrow("closed");
	await expect(client.stop()).rejects.toThrow("closed");
}

async function replay(trace: Action[]) {
	const held: PromiseWithResolvers<void>[] = [];
	const server = new FakeObs({
		beforeRequest(type) {
			if (type !== "GetOutputList") return;
			const rpc = Promise.withResolvers<void>();
			held.push(rpc);
			return rpc.promise;
		},
	});
	using _ = server.install();
	const client = await connect();
	const socket = server.sockets[0];
	const handle = server.handle.bind(server);
	// Deliver output events independently of the RPC response.
	const sent: string[] = [];
	server.handle = (type, data) => {
		if (type === "StartStream" || type === "StopStream") {
			sent.push(type);
			return;
		}
		return handle(type, data);
	};
	let state = initial;
	const pending = { configure: 0, start: 0, stop: 0 };
	function track(kind: keyof typeof pending, promise: Promise<unknown>) {
		pending[kind]++;
		const done = () => pending[kind]--;
		void promise.then(done, done);
	}
	for (const action of trace) {
		sent.length = 0;
		switch (action) {
			case "configure":
				track(action, client.configure(MOQ));
				break;
			case "reply":
				held.shift()?.resolve();
				break;
			case "fail":
				held.shift()?.reject([500, "injected"]);
				break;
			case "start":
			case "stop":
				if (state.configuring) await expect(client[action]()).rejects.toThrow("configure()");
				else track(action, client[action]());
				break;
			case "close":
				client.close();
				break;
			default:
				server.stream(action, !["STARTING", "STOPPED"].includes(action));
		}
		const allowed = !state.configuring && (action === "start" || action === "stop");
		state = step(state, action);
		// Drain all promise continuations, without advancing a single deadline.
		await new Promise<void>((resolve) => setImmediate(resolve));
		expect(sent).toEqual(allowed ? [action === "start" ? "StartStream" : "StopStream"] : []);
		expect(client.stream.peek()).toBe(state.stream);
		expect(pending).toEqual({ configure: state.configuring, start: Number(state.start), stop: Number(state.stop) });
		if (!state.closed) expect(held).toHaveLength(Number(state.configuring > 0));
		// The BFS merges a handoff with the shorter one-configure trace. Probe the
		// guard here too, before deduplication can hide an early reset of the count.
		if ((action === "reply" || action === "fail") && state.configuring) {
			const start = client.start();
			const stop = client.stop();
			expect(sent).toHaveLength(0);
			await expect(start).rejects.toThrow("configure()");
			await expect(stop).rejects.toThrow("configure()");
		}
	}
	await checkClosed(client, server, socket);
	for (const rpc of held) rpc.resolve();
	expect(pending).toEqual({ configure: 0, start: 0, stop: 0 });
}

test("BFS replays every queue, output event, transition and close edge", async () => {
	const queue: { state: Lifecycle; trace: Action[] }[] = [{ state: initial, trace: [] }];
	const seen = new Set([JSON.stringify(initial)]);
	for (const { state, trace } of queue) {
		const actions: Action[] = ["close", ...(Object.keys(events) as (keyof typeof events)[])];
		if (state.configuring < 2) actions.push("configure");
		if (state.configuring) actions.push("reply", "fail");
		if (!state.start || state.configuring) actions.push("start");
		if (!state.stop || state.configuring) actions.push("stop");
		for (const action of actions) {
			const path = [...trace, action];
			const next = step(state, action);
			try {
				await replay(path);
			} catch (cause) {
				throw new Error(path.join(" → "), { cause });
			}
			const key = JSON.stringify(next);
			if (!next.closed && !seen.has(key)) {
				seen.add(key);
				queue.push({ state: next, trace: path });
			}
		}
	}
});

// Between configure calls, only OBS persists. Keep the actual profile contents for
// replay and identify states up to renaming the one possible scratch profile.
function snapshot(server: FakeObs) {
	const { current, profiles, videos, persistent, layersFresh } = server;
	return { current, profiles, videos, persistent, layersFresh };
}
type Snapshot = ReturnType<typeof snapshot>;
function profileKey({ current, profiles, videos, persistent, layersFresh }: Snapshot) {
	return JSON.stringify([
		current,
		[...profiles].map(([name, params]) => [name, [...params]]),
		[...videos],
		[...persistent],
		layersFresh,
	]).replaceAll(/__moq_reload_[a-f0-9-]+/g, "scratch");
}

// Reduce committed RPCs independently of the client. Creation needs a durable
// bootstrap. After a video reset we must switch away and back before clearing PendingReload.
function journal(server: Snapshot, target: string) {
	return {
		current: server.current,
		inherited: Object.hasOwn(server.persistent.get("moq.inherited") ?? {}, target),
		pending: server.profiles.get(target)?.has("MoQ.PendingReload") ?? false,
		fresh: server.layersFresh,
		// Names are user-controlled. Only this attempt's acknowledged creation
		// authorizes removal, even when an older profile looks like a scratch.
		scratch: [...server.profiles.keys()].find((name) => name.startsWith("__moq_reload_")) ?? "",
		owned: false,
		reloaded: false,
	};
}
type Journal = ReturnType<typeof journal>;

function applyRpc(state: Journal, target: string, { type, data = {} }: Logged): Journal {
	const name = String(data.profileName);
	switch (type) {
		case "SetPersistentData":
			return { ...state, inherited: Object.hasOwn(data.slotValue as object, target) };
		case "CreateProfile":
			if (name === target) expect(state.inherited).toBeTrue();
			else {
				expect(name).toStartWith("__moq_reload_");
				expect(state.pending).toBeTrue();
			}
			return {
				...state,
				current: name,
				scratch: name === target ? state.scratch : name,
				owned: name !== target,
				fresh: true,
			};
		case "SetCurrentProfile":
			return { ...state, current: name, fresh: true, reloaded: name === target && state.pending };
		case "RemoveProfile":
			expect(state.owned).toBeTrue();
			expect(name).toBe(state.scratch);
			expect(state.current).not.toBe(name);
			return { ...state, scratch: "", owned: false };
		case "SetVideoSettings":
			expect(state.pending).toBeTrue();
			return { ...state, fresh: false };
		case "SetProfileParameter":
			if (data.parameterName !== "PendingReload") return state;
			expect(state.current).toBe(target);
			if (data.parameterValue === null) {
				expect(state.reloaded).toBeTrue();
				expect(state.fresh).toBeTrue();
				expect(state.owned).toBeFalse();
			}
			return { ...state, pending: data.parameterValue !== null, reloaded: false };
		default:
			return state;
	}
}

type Fault = { at: number; kind: "reject" | "disconnect" | "miss" | "close" | "stream" };
async function attempt(
	from: Snapshot,
	target: string,
	destination: Config["destination"] = MOQ.destination,
	fault?: Fault,
) {
	const server = Object.assign(new FakeObs(), structuredClone(from));
	using _ = server.install();
	const client = await connect();
	const socket = server.sockets[0];
	server.log = [];
	const handle = server.handle.bind(server);
	const emit = server.emit.bind(server);
	const guards: Promise<unknown>[] = [];
	const committed: Logged[] = [];
	let interrupted = "";
	let waiting = false;
	server.emit = (type, data) => {
		if (waiting && type === "CurrentProfileChanged") {
			waiting = false;
			emit(type, { profileName: "unrelated" });
			return;
		}
		emit(type, data);
	};
	server.handle = (type, data) => {
		const inject = !interrupted && server.log.length === fault?.at;
		if (inject) {
			interrupted = type;
			if (fault?.kind === "stream") {
				server.stream("STARTING", false);
				server.stream("STARTED", true);
			}
			if (fault?.kind === "reject") throw [500, "injected"];
			waiting = fault?.kind === "miss" || fault?.kind === "close";
		}
		if ((!fault || inject) && type !== "StartStream" && type !== "StopStream") {
			guards.push(
				client.start().catch((error) => error),
				client.stop().catch((error) => error),
			);
		}
		const result = handle(type, data);
		committed.push({ type, data });
		if (inject && fault?.kind === "disconnect") client.close();
		return result;
	};
	const result = client
		.configure({
			destination,
			profile: target,
			video: { fps: 60, bitrate: 1_000_000 },
			audio: { bitrate: 128_000 },
		})
		.catch((error: unknown) => error);
	if (fault?.kind === "close" || fault?.kind === "miss") {
		await clock.advance(Duration.ZERO);
		expect(server.log).toHaveLength(fault.at + 1);
		if (fault.kind === "close") client.close();
		else await clock.fire();
	}
	const outcome = await result;
	if (fault?.kind === "stream") {
		expect(client.stream.peek()).toBe("live");
		server.stream("STOPPED", false);
	}
	const after = snapshot(server);
	const expected = committed.reduce((state, rpc) => applyRpc(state, target, rpc), journal(from, target));
	expect(journal(after, target)).toMatchObject({
		current: expected.current,
		pending: expected.pending,
		inherited: expected.inherited,
		fresh: expected.fresh,
		scratch: expected.scratch,
	});
	for (const error of await Promise.all(guards)) expect(String(error)).toContain("configure()");
	if (fault) expect(interrupted).not.toBe("");
	if (fault && (fault.kind !== "stream" || outcome instanceof Error)) {
		if (fault.kind === "stream") {
			expect(outcome).toBeInstanceOf(RequestError);
			expect(String(outcome)).toContain("output running");
		}
		expect(outcome).toBeInstanceOf(Error);
		if (fault.kind === "reject") expect(outcome).toMatchObject({ request: interrupted, code: 500 });
		if (fault.kind === "disconnect") expect(server.log).toHaveLength(fault.at + 1);
		// An unconfirmed switch or failed cleanup RPC must leave the marker for retry.
		if (expected.owned) {
			expect(expected.pending).toBeTrue();
			if (client.closed.peek() === undefined && expected.current !== expected.scratch) {
				expect(["GetProfileList", "RemoveProfile"]).toContain(interrupted);
			}
		}
	} else {
		expect(outcome).toMatchObject({ profile: target, encoder: "nvenc" });
		expect(expected).toMatchObject({
			current: target,
			pending: false,
			inherited: false,
			fresh: true,
			owned: false,
		});
		expect(server.video).toMatchObject({ baseWidth: 1080, baseHeight: 1920, fpsNumerator: 60 });
		expect(server.param("Audio", "SampleRate")).toBe("44100");
		expect(server.param("Audio", "ChannelSetup")).toBe("Mono");
		expect(server.param("Stream1", "WHIPSimulcastTotalLayers")).toBe(destination.kind === "whip" ? "1" : "3");
	}
	server.log = [];
	server.handle = handle;
	if (client.closed.peek() === undefined) {
		await client.start();
		await client.stop();
	}
	await checkClosed(client, server, socket);
	return { after, log: committed };
}

test("pending reload and a matching name do not authorize deleting an existing profile", async () => {
	const server = obs();
	const other = `__moq_reload_${crypto.randomUUID()}`;
	server.profiles.set(other, new Map([["SimpleOutput.StreamEncoder", "nvenc"]]));
	server.profiles.get("Untitled")?.set("MoQ.PendingReload", "true");
	server.activate(other);
	const client = await connect();
	await client.configure({ ...MOQ, profile: "Untitled" });
	expect(server.profiles.get(other)?.get("SimpleOutput.StreamEncoder")).toBe("nvenc");
	expect(server.log.some((rpc) => rpc.type === "RemoveProfile")).toBeFalse();
	client.close();
});

test.each([
	["MoQ", MOQ.destination],
	["Untitled", MOQ.destination],
	["MoQ", WHIP],
])("BFS retries every reachable profile journal after each RPC interruption (%s, %s)", async (target, destination) => {
	const server = new FakeObs();
	server.profiles.set(
		"Untitled",
		new Map([
			["SimpleOutput.StreamEncoder", "nvenc"],
			["Audio.SampleRate", "44100"],
			["Audio.ChannelSetup", "Mono"],
		]),
	);
	const queue = [snapshot(server)];
	const seen = new Set([profileKey(queue[0])]);
	function enqueue(state: Snapshot) {
		const key = profileKey(state);
		if (seen.has(key)) return;
		seen.add(key);
		queue.push(state);
	}
	for (const state of queue) {
		// Discover the RPC alphabet for this concrete retry (including short-circuited reads).
		const { after, log } = await attempt(state, target, destination);
		enqueue(after);
		for (const [at, { type }] of log.entries()) {
			const kinds: Fault["kind"][] = ["reject", "disconnect"];
			if (type !== "GetOutputList") kinds.push("stream");
			if (type === "CreateProfile" || type === "SetCurrentProfile") kinds.push("miss", "close");
			for (const kind of kinds) {
				try {
					enqueue((await attempt(state, target, destination, { at, kind })).after);
				} catch (cause) {
					throw new Error(`${kind} #${at} ${type} from ${profileKey(state)}`, { cause });
				}
			}
		}
	}
});
