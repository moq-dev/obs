import assert from "node:assert/strict";
import { captureDelay } from "./clock.ts";

import { publish } from "./source.ts";

const origin = "http://127.0.0.1:18000";
const playlist = "http://127.0.0.1:18888/live/demo/index.m3u8";
const env = { PATH: process.env.PATH };
async function decode(leg: "moq" | "rtmp") {
	const relay =
		leg === "moq"
			? Bun.spawn(
					[
						"moq",
						"--log-level",
						"error",
						"--connect",
						"http://127.0.0.1:14443",
						"--broadcast",
						"demo.hang",
						"export",
						"h264",
					],
					{ env, stdout: "pipe", stderr: "inherit" },
				)
			: undefined;
	try {
		const decoder = Bun.spawn(
			[
				"ffmpeg",
				"-loglevel",
				"error",
				"-xerror",
				"-i",
				relay ? "pipe:0" : playlist,
				"-vf",
				"crop=640:24:0:0,scale=32:1",
				"-frames:v",
				"2",
				"-pix_fmt",
				"gray",
				"-f",
				"rawvideo",
				"pipe:1",
			],
			{ stdin: relay?.stdout ?? "ignore", stdout: "pipe", stderr: "inherit" },
		);
		const frames = await new Response(decoder.stdout).bytes();
		assert.equal(await decoder.exited, 0);
		assert.equal(frames.length, 64);
		assert.notDeepEqual(frames.subarray(0, 32), frames.subarray(32));
		for (const offset of [0, 32])
			assert.notEqual(captureDelay(frames.subarray(offset), 1), undefined, `${leg} timestamp missing`);
		console.log(leg, "decoded two clock frames");
	} finally {
		relay?.kill();
		await relay?.exited;
	}
}

async function route(disable?: "moq" | "rtmp") {
	const url = new URL("/v1/break-glass", origin);
	if (disable) url.searchParams.set("disable", disable);
	const res = await fetch(url, { method: disable ? "POST" : "DELETE", headers: { Origin: origin } });
	assert(res.ok);
	assert.equal(((await res.json()) as { streams_notified: number }).streams_notified, 1);
}

async function status() {
	const res = await fetch(`${origin}/v1/streams`);
	assert(res.ok);
	return (await res.json()) as { id?: string; started?: number; states: Record<string, string> };
}
assert.equal(await (await fetch(`${origin}/playback`)).json(), playlist, "Smoke requires a local HLS origin");
assert.equal((await status()).started, undefined, "Stop other publishers first");
// Overrides outlive streams, so clear any the page left behind.
assert((await fetch(`${origin}/v1/break-glass`, { method: "DELETE", headers: { Origin: origin } })).ok);
const encoder = publish(true);
const progress = encoder.stdout.getReader();
process.on("exit", () => encoder.kill());
let id: string | undefined;
async function check(disable?: "moq" | "rtmp") {
	const expected = {
		moq: disable === "moq" ? "disabled" : "connected",
		rtmp: disable === "rtmp" ? "disabled" : "connected",
	};
	// Advance on real encoder events while the command propagates and the next keyframe arrives.
	while (!(await progress.read()).done) {
		const current = await status();
		if (id !== undefined) assert.equal(current.id, id, "Encoder disconnected");
		if (current.states.moq !== expected.moq || current.states.rtmp !== expected.rtmp) continue;
		assert(current.id);
		id = current.id;
		// The registry publishes the policy before the sink task finishes closing.
		if (disable === "moq") {
			const announced = await fetch("http://127.0.0.1:14443/announced");
			assert(announced.ok);
			if ((await announced.text()).trim()) continue;
		}
		// The playlist is withdrawn with the RTMP leg and appears only after its first segments.
		const hls = await fetch(playlist);
		await hls.body?.cancel();
		if (hls.ok === (disable === "rtmp")) continue;
		if (!hls.ok) assert.equal(hls.status, 404);
		if (disable !== "moq") await decode("moq");
		if (disable !== "rtmp") await decode("rtmp");
		assert.deepEqual(await status(), { id, started: current.started, states: expected });
		return;
	}
	throw Error(`FFmpeg finished before the origins reached ${JSON.stringify(expected)}`);
}
try {
	await check();
	for (const leg of ["moq", "rtmp"] as const) {
		await route(leg);
		await check(leg);
		await route();
		await check();
	}
} finally {
	encoder.kill();
	await encoder.exited;
}
