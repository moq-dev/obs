import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

process.chdir(import.meta.dir);
const origin = "http://127.0.0.1:18000";
const target = process.env.RTMP_URL;
const playback = process.env.HLS_URL;
if (target !== undefined || playback !== undefined) {
	if (
		!target ||
		!playback ||
		!["rtmp:", "rtmps:"].includes(new URL(target).protocol) ||
		!["http:", "https:"].includes(new URL(playback).protocol)
	)
		throw Error("Set RTMP_URL and HLS_URL together with full publish and playback URLs");
}
const build = await Bun.build({ entrypoints: ["./page.ts"], target: "browser" });
if (!build.success) throw new AggregateError(build.logs);
const token = crypto.randomUUID();
const dir = mkdtempSync(join(tmpdir(), "moq-demo-"));
const children: Bun.Subprocess[] = [];
function launch(cmd: string[], env: NodeJS.ProcessEnv = { PATH: process.env.PATH }) {
	const child = Bun.spawn(cmd, { stdout: "inherit", stderr: "inherit", env });
	children.push(child);
	void child.exited.then((code) => {
		console.error(cmd[0], "exited", code);
		process.exit(1);
	});
}
process.on("exit", () => {
	for (const child of children) child.kill();
	rmSync(dir, { recursive: true, force: true });
});
process.on("SIGINT", () => process.exit());
process.on("SIGTERM", () => process.exit());

const config = join(dir, "config.toml");
const template = await Bun.file("dual-active.toml").text();
await Bun.write(
	config,
	target ? template.replace('"rtmp://127.0.0.1:11935/live/demo"', () => JSON.stringify(target)) : template,
);
launch(["moq-relay", "relay.toml"]);
if (!target) launch(["mediamtx", "mediamtx.yml"]);
launch([Bun.argv[2], "--config", config], {
	PATH: process.env.PATH,
	MOQ_INGEST_ADMIN_TOKEN: token,
	MOQ_INGEST_ADMIN_BIND: "127.0.0.1:18080",
	MOQ_INGEST_RTMP_BIND: "127.0.0.1:1935",
});

const server = Bun.serve({
	hostname: "127.0.0.1",
	port: 18000,
	async fetch(req) {
		const url = new URL(req.url);
		if (req.headers.get("host") !== new URL(origin).host) return new Response(null, { status: 403 });
		const path = url.pathname;
		if (req.method === "GET") {
			if (path === "/") return new Response(Bun.file("index.html"), { headers: { "X-Frame-Options": "DENY" } });
			if (path === "/page.js") return new Response(build.outputs[0]);
			if (path === "/playback") return Response.json(playback ?? "http://127.0.0.1:18888/live/demo/index.m3u8");
		}
		const headers = { Authorization: `Bearer ${token}`, "Content-Type": "application/json" };
		const admin = "http://127.0.0.1:18080";
		if (path === "/v1/streams" && req.method === "GET") {
			const res = await fetch(admin + path, { headers });
			if (!res.ok) return new Response(null, { status: res.status });
			const { streams } = (await res.json()) as {
				streams: { id: string; started_at: number; targets: { group: string; state: string }[] }[];
			};
			const stream = streams[0];
			const states = Object.fromEntries(stream?.targets.map((t) => [t.group, t.state]) ?? []);
			// RTMP handshake precedes codec discovery. Opening HLS any earlier gets a 404.
			if (!target && states.rtmp === "connected") {
				const muxers = await fetch("http://127.0.0.1:19997/v3/hlsmuxers/list");
				if (!muxers.ok) return new Response(null, { status: muxers.status });
				const { items } = (await muxers.json()) as { items: { path: string }[] };
				if (!items.some((m) => m.path === "live/demo")) states.rtmp = "starting HLS";
			}
			return Response.json({ id: stream?.id, started: stream?.started_at, states });
		}
		if (path === "/v1/break-glass" && req.headers.get("origin") === origin) {
			const group = url.searchParams.get("disable");
			if (req.method === "DELETE" || (req.method === "POST" && (group === "moq" || group === "rtmp"))) {
				return fetch(admin + path, {
					method: req.method,
					headers,
					body: req.method === "POST" ? JSON.stringify({ disabled_groups: [group] }) : undefined,
				});
			}
		}
		return new Response(null, { status: 404 });
	},
});
console.log("Compare at", server.url.href);
