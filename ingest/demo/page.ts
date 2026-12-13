import "@moq/watch/element";
import Hls from "hls.js";

import { captureDelay } from "./clock.ts";

function required<T>(value: T | null | undefined): T {
	if (value == null) throw Error("Missing comparison page element or playback clock");
	return value;
}
const watch = required(document.querySelector("moq-watch"));
const canvas = required(document.querySelector("canvas"));
const video = required(document.querySelector("video"));
const error = required(document.querySelector("#error"));
const encoder = required(document.querySelector("#encoder"));
const playback: string = await (await fetch("/playback")).json();
const sample = document.createElement("canvas");
sample.width = 32;
sample.height = 1;
const ctx = required(sample.getContext("2d", { willReadFrequently: true }));

// Sample the middle of each clock cell even after a rendition resize.
function latency(frame: HTMLVideoElement | HTMLCanvasElement) {
	const [width, height] =
		frame instanceof HTMLVideoElement ? [frame.videoWidth, frame.videoHeight] : [frame.width, frame.height];
	if (!width || !height) return "—";
	ctx.drawImage(frame, 0, 0, width, height / 15, 0, 0, 32, 1);
	const pixels = ctx.getImageData(0, 0, 32, 1).data;
	const ms = captureDelay(pixels, 4);
	return ms === undefined ? "—" : `${ms} ms`;
}

function pane(id: string, player: typeof watch | typeof video) {
	const section = required(document.getElementById(id));
	section.append(required(document.querySelector("template")).content.cloneNode(true));
	const status = required(section.querySelector("output"));
	const [delay, startup, freezes] = section.querySelectorAll("dd");
	const button = required(section.querySelector("button"));
	const audio = required(section.querySelector("small"));
	button.onclick = () => {
		player.muted = !player.muted;
		button.textContent = player.muted ? "Unmute" : "Mute";
	};
	let last: number | undefined;
	let count = 0;
	let total = 0;

	return {
		status,
		frame(now: number) {
			if (last === undefined) startup.textContent = `${Math.round(now - required(start))} ms`;
			else if (now - last >= 500) {
				count++;
				total += now - last;
			}
			last = now;
		},
		update(now: number) {
			const gap = last !== undefined && now - last >= 500 ? now - last : 0;
			freezes.textContent = `${count + Number(gap > 0)} · ${((total + gap) / 1000).toFixed(1)} s`;
			if (last !== undefined) delay.textContent = latency(player === watch ? canvas : video);
			const stalled =
				player === watch
					? watch.audio.out.stalled.peek() || !watch.audio.out.timestamp.peek()
					: video.readyState < 3 || video.paused;
			audio.textContent = player.muted ? "Muted" : stalled ? "Audio waiting" : "Audio playing";
		},
	};
}

const moq = pane("moq", watch);
const rtmp = pane("rtmp", video);
let start: number | undefined;
let hls: Hls | undefined;
let retry: ReturnType<typeof setTimeout> | undefined;
let lastTimestamp: number | undefined;
let animation: number;
function paint() {
	const timestamp = watch.renderer.out.timestamp.peek()?.asMicros();
	if (timestamp !== undefined && timestamp !== lastTimestamp) moq.frame(performance.now());
	lastTimestamp = timestamp;
	animation = requestAnimationFrame(paint);
}
let callback = video.requestVideoFrameCallback(onVideo);
function onVideo() {
	rtmp.frame(performance.now());
	callback = video.requestVideoFrameCallback(onVideo);
}

function stopHls() {
	clearTimeout(retry);
	hls?.destroy();
	hls = undefined;
	video.removeAttribute("src");
	video.load();
}
function startHls() {
	if (Hls.isSupported()) {
		hls = new Hls();
		hls.on(Hls.Events.ERROR, (_, data) => {
			if (!data.fatal) return;
			// Origins publish the playlist only after the first segments, well after the RTMP handshake.
			if (data.details === Hls.ErrorDetails.MANIFEST_LOAD_ERROR && data.response?.code === 404) {
				stopHls();
				retry = setTimeout(startHls, 500);
				return;
			}
			error.textContent = `HLS playback failed (${data.details}). Check the playback URL and CORS, then reload.`;
		});
		hls.attachMedia(video);
		hls.loadSource(playback);
	} else if (video.canPlayType("application/vnd.apple.mpegurl")) video.src = playback;
	else throw Error("This browser cannot play HLS.");
}

const controller = new AbortController();
const signal = controller.signal;
async function refresh() {
	const response = await fetch("/v1/streams", { signal });
	if (!response.ok) throw Error(`Stream status unavailable (${response.status})`);
	const { started, states } = (await response.json()) as { started?: number; states: Record<string, string> };
	if (started !== undefined) {
		encoder.textContent = `Encoder connected since ${new Date(started * 1000).toLocaleTimeString()}`;
		if (start === undefined) {
			start = performance.now();
			watch.setAttribute("url", "http://127.0.0.1:14443");
			paint();
		}
	} else encoder.textContent = "Waiting for rtmp://127.0.0.1:1935/live/demo";
	for (const [group, panel] of Object.entries({ moq, rtmp })) {
		const state = states[group] ?? "idle";
		if (group === "rtmp" && state !== panel.status.dataset.state) {
			if (state === "connected") startHls();
			else if (panel.status.dataset.state === "connected") stopHls();
		}
		panel.status.textContent = state;
		panel.status.dataset.state = state;
	}
}

for (const button of document.querySelectorAll<HTMLButtonElement>("nav button")) {
	button.onclick = () => {
		const group = button.dataset.disable;
		error.textContent = "";
		void fetch(group ? `/v1/break-glass?disable=${group}` : "/v1/break-glass", {
			method: group ? "POST" : "DELETE",
			signal,
		})
			.then((response) => {
				if (!response.ok) throw Error(`Cutover failed (${response.status})`);
			})
			.catch(report);
	};
}
function report(reason: unknown) {
	if (!signal.aborted) error.textContent = String(reason);
}
let timer: ReturnType<typeof setTimeout>;
async function poll() {
	try {
		await refresh();
	} catch (reason) {
		report(reason);
	}
	if (!signal.aborted) timer = setTimeout(() => void poll(), 500);
}
void poll();
const metrics = setInterval(() => {
	const now = performance.now();
	moq.update(now);
	rtmp.update(now);
}, 200);
// Teardown is final, so restart from scratch when the back/forward cache restores the page.
window.addEventListener("pageshow", (event) => {
	if (event.persisted) location.reload();
});
window.addEventListener("pagehide", () => {
	controller.abort();
	clearInterval(metrics);
	clearTimeout(timer);
	cancelAnimationFrame(animation);
	video.cancelVideoFrameCallback(callback);
	stopHls();
	watch.close();
});
