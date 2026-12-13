import * as Watch from "@moq/watch";
import { overlay } from "./overlay.ts";
import { parse } from "./params.ts";

const canvas = document.querySelector("canvas");
const status = document.querySelector<HTMLElement>("#status");
if (!canvas || !status) throw new Error("index.html is missing its canvas or #status");

try {
	const params = parse(new URL(location.href));

	// A private connection: it presents the token at every redial and reconnects on its own.
	const connection = new Watch.Net.Connection({
		url: params.url,
		tokens: params.token === undefined ? undefined : [params.token],
	});
	const player = new Watch.Player({
		origin: connection.origin,
		name: Watch.Net.Path.from(params.broadcast),
		// OBS may report a source's page hidden; it composites the canvas regardless.
		video: { canvas, visible: "always" },
		audio: { muted: params.muted },
		viewer: { viewers: connection.viewers },
	});

	// A fatal state the operator must fix stays on screen; a connecting or offline broadcast stays
	// transparent so the scene shows through.
	new Watch.Signals.Effect((effect) => {
		const failed = effect.get(connection.error);
		const state = effect.get(player.broadcast.out.status);
		const refused = effect.get(player.broadcast.out.error);
		if (failed) status.textContent = `connection failed: ${failed.message}`;
		else if (state === "error") status.textContent = `broadcast refused: ${refused?.message ?? "unknown"}`;
		else if (state === "unsupported") status.textContent = "broadcast needs a newer @moq/watch";
		else status.textContent = "";
	});

	if (params.debug) overlay(document.body, connection, player);
} catch (error) {
	status.textContent = String(error);
	throw error;
}
