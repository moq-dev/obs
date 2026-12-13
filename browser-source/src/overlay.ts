import * as Watch from "@moq/watch";
import { type Capabilities, describe, probe } from "./probe.ts";

const PERIOD = Watch.Clock.Duration.secs(1);

/**
 * Show live playback stats and the browser's capabilities in a corner of the page, refreshed every
 * second, and log each sample as JSON so a remote debugger or console capture can record a run.
 */
export function overlay(parent: HTMLElement, connection: Watch.Net.Connection, player: Watch.Player): void {
	const pre = document.createElement("pre");
	pre.id = "debug";
	parent.append(pre);

	let caps: Capabilities | undefined;
	probe().then(
		(value) => {
			caps = value;
			console.info("moq-browser-source capabilities", JSON.stringify(value));
		},
		(error: unknown) => console.error("capability probe failed", error),
	);

	let last: { at: number; frames: number; bytes: number } | undefined;
	const effect = new Watch.Signals.Effect();
	effect.interval(() => {
		const at = performance.now();
		const video = player.video.out.stats.peek();
		const audio = player.audio.out.stats.peek();
		const config = player.video.source.out.config.peek();
		const audioConfig = player.audio.source.out.config.peek();

		const elapsed = last ? (at - last.at) / 1000 : 0;
		// The counters restart with a new decoder (a rendition switch or reconnect): no rate for that second.
		const delta = video && last && elapsed > 0 && video.frames >= last.frames ? video : undefined;
		const fps = delta && last ? (delta.frames - last.frames) / elapsed : undefined;
		const kbps = delta && last ? ((delta.bytes - last.bytes) * 8) / elapsed / 1000 : undefined;
		last = video ? { at, frames: video.frames, bytes: video.bytes } : undefined;

		const sample = {
			transport: connection.transport.peek() ?? connection.status.peek(),
			broadcast: player.broadcast.out.status.peek(),
			delayMs: Math.round(player.sync.out.delay.peek().asMillis()),
			video: config && {
				codec: config.codec,
				size: `${config.codedWidth ?? "?"}x${config.codedHeight ?? "?"}`,
				catalogFps: config.framerate,
				decodedFps: fps === undefined ? undefined : Number(fps.toFixed(1)),
				kbps: kbps === undefined ? undefined : Math.round(kbps),
				late: video?.late,
				stalls: video?.stalls,
				errors: video?.errors,
			},
			audio: audioConfig && {
				codec: audioConfig.codec,
				sampleRate: audioConfig.sampleRate,
				underruns: audio?.underruns,
				skips: audio?.skips,
				late: audio?.late,
			},
		};
		console.info("moq-browser-source sample", JSON.stringify(sample));

		pre.textContent = [
			`transport ${sample.transport}, broadcast ${sample.broadcast}, delay ${sample.delayMs} ms`,
			sample.video
				? `video ${sample.video.codec} ${sample.video.size} @ ${sample.video.decodedFps ?? "?"}/${sample.video.catalogFps ?? "?"} fps, ${sample.video.kbps ?? "?"} kbps, late ${sample.video.late ?? 0}, stalls ${sample.video.stalls ?? 0}, errors ${sample.video.errors ?? 0}`
				: "video none",
			sample.audio
				? `audio ${sample.audio.codec} ${sample.audio.sampleRate} Hz, underruns ${sample.audio.underruns ?? 0}, skips ${sample.audio.skips ?? 0}, late ${sample.audio.late ?? 0}`
				: "audio none",
			"",
			...(caps ? describe(caps) : ["probing capabilities..."]),
		].join("\n");
	}, PERIOD);
}
