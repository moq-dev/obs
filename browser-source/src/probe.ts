import * as Watch from "@moq/watch";

/** What the embedded browser offers the player, captured once for the benchmark report. */
export interface Capabilities {
	userAgent: string;
	secureContext: boolean;
	visibility: DocumentVisibilityState;
	webtransport: boolean;
	webgpu: string | undefined;
	webgl: string | undefined;
	video: Record<string, Support>;
	audio: Record<string, boolean>;
}

/**
 * WebCodecs decode support for one codec. Chromium treats `prefer-hardware` as a requirement, so
 * `hardware` reports whether a hardware decoder exists and `software` whether a fallback does.
 */
export interface Support {
	hardware: boolean;
	software: boolean;
}

// 1080p at the highest benchmark frame rate (60), so the level admits both runs.
const VIDEO: Record<string, string> = {
	"H.264 High 4.2": "avc1.64002a",
	"HEVC Main 4.1": "hvc1.1.6.L123.B0",
	"AV1 Main 4.1": "av01.0.09M.08",
	"VP9 Profile 0": "vp09.00.41.08",
};

const AUDIO: Record<string, string> = {
	Opus: "opus",
	"AAC-LC": "mp4a.40.2",
};

/** Probe transport, GPU, and codec support in the running browser. */
export async function probe(): Promise<Capabilities> {
	const video: Record<string, Support> = {};
	for (const [name, codec] of Object.entries(VIDEO)) {
		video[name] = {
			hardware: await decodes(codec, "prefer-hardware"),
			software: await decodes(codec, "prefer-software"),
		};
	}

	const audio: Record<string, boolean> = {};
	for (const [name, codec] of Object.entries(AUDIO)) {
		audio[name] = await supported(() =>
			AudioDecoder.isConfigSupported({ codec, sampleRate: 48_000, numberOfChannels: 2 }),
		);
	}

	return {
		userAgent: navigator.userAgent,
		secureContext: window.isSecureContext,
		visibility: document.visibilityState,
		webtransport: Watch.Net.Connection.isWebTransportSupported(),
		webgpu: await webgpu().catch(() => undefined),
		webgl: webgl(),
		video,
		audio,
	};
}

function decodes(codec: string, hardwareAcceleration: HardwareAcceleration): Promise<boolean> {
	return supported(() =>
		VideoDecoder.isConfigSupported({ codec, codedWidth: 1920, codedHeight: 1080, hardwareAcceleration }),
	);
}

async function supported(check: () => Promise<{ supported?: boolean }>): Promise<boolean> {
	try {
		return (await check()).supported === true;
	} catch {
		// No WebCodecs at all (a ReferenceError) or a codec string it cannot parse: unsupported, not a page failure.
		return false;
	}
}

// Rejects where CEF runs without GPU acceleration or predates `GPUAdapter.info`; the caller reports that as none.
async function webgpu(): Promise<string | undefined> {
	const adapter = await navigator.gpu?.requestAdapter();
	if (!adapter) return undefined;
	const { vendor, architecture, description } = adapter.info;
	return [vendor, architecture, description].filter(Boolean).join(" ") || "available";
}

function webgl(): string | undefined {
	const gl = document.createElement("canvas").getContext("webgl2");
	if (!gl) return undefined;
	// Chromium returns the unmasked renderer, such as "ANGLE (NVIDIA, ... Direct3D11 ...)".
	return String(gl.getParameter(gl.RENDERER));
}

/** Render capabilities as overlay lines. */
export function describe(caps: Capabilities): string[] {
	const yes = (value: boolean) => (value ? "yes" : "no");
	return [
		caps.userAgent,
		`secure context ${yes(caps.secureContext)}, visibility ${caps.visibility}, WebTransport ${yes(caps.webtransport)}`,
		`WebGPU ${caps.webgpu ?? "no"}`,
		`WebGL ${caps.webgl ?? "no"}`,
		...Object.entries(caps.video).map(([name, s]) => `${name}: hw ${yes(s.hardware)}, sw ${yes(s.software)}`),
		Object.entries(caps.audio)
			.map(([name, ok]) => `${name} ${yes(ok)}`)
			.join(", "),
	];
}
