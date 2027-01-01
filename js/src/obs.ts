import { Duration, now, sleep, timeout } from "@moq/clock";
import { Effect, type GetPromise, type Getter, race, Signal } from "@moq/signals";
import * as z from "zod/mini";
import { BrowserStallError, RequestError } from "./error.ts";
import { Session } from "./session.ts";

/** obs-websocket's default port. */
export const PORT = 4455;

// The OBS release plugin/buildspec.json builds the plugin against; `just plugin check` keeps them equal.
const PLUGIN_OBS = "33.0.3";

// The profile `configure` uses unless told otherwise.
const PROFILE = "MoQ";

// How often `stats` refreshes while live: obs-websocket emits no stats event.
const POLL = Duration.secs(1);

// A profile switch runs on OBS's UI thread after the request returns; it takes milliseconds.
const SWITCH_TIMEOUT = Duration.secs(10);

// A profile parameter `configure` sets while a reload is owed, so a retry finishes it.
const PENDING = ["MoQ", "PendingReload"] as const;

const ENCODER = ["SimpleOutput", "StreamEncoder"] as const;

// The obs-websocket slot holding, per profile `configure` is creating, the video and encoder it copies from
// the profile it came from. It is global since OBS switches to a new profile as it creates it.
const INHERITED = { realm: "OBS_WEBSOCKET_DATA_REALM_GLOBAL", slotName: "moq.inherited" } as const;

// How long `start` waits to hear the stream went live or stopped. A start that fails in OBS
// before connecting shows an error dialog and emits neither, so this is the only sign of it.
const START_TIMEOUT = Duration.secs(30);

// A temporary Browser Source that tells whether OBS's browser engine draws anything. The name is fixed so the
// next check finds one left behind by a dropped connection, and the URL tells it from a user's source.
const PROBE = "MoQ browser check (temporary)";
const PROBE_SIDE = 16;
const PROBE_SETTINGS = {
	// The root element's background, since OBS's default CSS makes the body transparent.
	url: "data:text/html,<html style='background:rgb(255,0,255)'>",
	width: PROBE_SIDE,
	height: PROBE_SIDE,
	reroute_audio: false,
};
// OBS paints a page only while its source is showing, so the probe is enabled but far outside any canvas.
// obs-websocket takes positions down to -90001.
const PROBE_POSITION = { positionX: -90_000, positionY: -90_000 };
// Events after which the probe may be on air, or no longer showing.
const PROBE_ENDS = [
	"StreamStateChanged",
	"RecordStateChanged",
	"ReplayBufferStateChanged",
	"VirtualcamStateChanged",
	"CurrentProgramSceneChanged",
	"CurrentPreviewSceneChanged",
	"StudioModeStateChanged",
	"CurrentSceneCollectionChanging",
];
const PROBE_POLL = Duration.millis(100);
// The slowest draw was 186 ms on OBS 33.1.0 (M5 Pro, right after launch, while the merge gate ran). A wrong verdict
// costs a needless restart, so this leaves slower Macs plenty of room.
const PROBE_TIMEOUT = Duration.secs(5);

// libobs holds at most this many video encoders per output (MAX_OUTPUT_VIDEO_ENCODERS), one per rendition.
const MAX_RENDITIONS = 10;
// Lowest bitrates in bits per second, above what a caller passing kbps would write.
const MIN_VIDEO_BPS = 10_000;
const MIN_AUDIO_BPS = 6_000;

/** How to reach OBS. */
export interface ConnectProps {
	/** Cancel the connection attempt, including its startup requests. Use AbortSignal.timeout for a deadline. */
	signal?: AbortSignal;
	/** The password set in OBS under Tools > WebSocket Server Settings. */
	password?: string;
	/** The obs-websocket port on this machine. Defaults to {@link PORT}. */
	port?: number;
}

/** What OBS reports about itself. */
export interface Version {
	/** The OBS Studio version, such as `32.2.2`. */
	obs: string;
	/** The obs-websocket version. */
	websocket: string;
}

/** Where `configure` points OBS's stream. */
export type Destination =
	| {
			kind: "moq";
			/** The relay URL, such as `https://relay.example.com/anon`. */
			url: string | URL;
			/** The broadcast path to publish under. */
			broadcast: string;
			/** A bearer token requires a secure relay URL without a jwt parameter. */
			token?: string;
			/** Video renditions to publish, 1 to 10, each at `i/N` of the output size and bitrate. Defaults to 1. */
			renditions?: number;
	  }
	| {
			kind: "rtmp";
			/** The RTMP(S) server URL, such as `rtmp://live.example.com/app`. */
			server: string | URL;
			/** The stream key. */
			key: string;
			/** OBS 33 Enhanced Broadcasting Custom Config Override. */
			multitrack?: Record<string, unknown>;
	  }
	| {
			kind: "whip";
			/** The WHIP endpoint. HTTPS is required except for loopback HTTP without a token. */
			url: string | URL;
			/** Optional bearer token sent to the WHIP endpoint. */
			token?: string;
	  };

/** What `configure` writes to the profile. Anything left out keeps the profile's value. */
export interface Config {
	/** The OBS profile to hold this destination, created when missing. Defaults to `MoQ`. */
	profile?: string;
	destination: Destination;
	video?: {
		/** The size OBS scales to before encoding; the canvas the scenes are laid out on stays. */
		size?: { width: number; height: number };
		/** Whole frames per second. */
		fps?: number;
		/** The top rendition's bitrate in bits per second (at least 10,000), rounded to the whole kbps OBS stores. */
		bitrate?: number;
	};
	audio?: {
		/** The audio bitrate in bits per second (at least 6,000), rounded to the whole kbps OBS stores. */
		bitrate?: number;
	};
}

/** A low-latency setting the profile's encoder cannot take from a profile. */
export type Ignored = "bframes" | "keyint" | "lookahead";

/** What `configure` applied. */
export interface Configured {
	/** The OBS profile now active. */
	profile: string;
	/** The profile's Simple output encoder, such as `x264` or `nvenc`. */
	encoder?: string;
	/** Low-latency settings this encoder keeps at its own defaults. */
	ignored: Ignored[];
}

/** The stream output's state. */
export type StreamState = "stopped" | "starting" | "live" | "reconnecting" | "stopping";

/** The stream output's counters while it runs. */
export interface Stats {
	/** Bytes the output has sent since it last (re)started. */
	bytes: number;
	/** Bits per second over the last second; absent until two samples exist. */
	bitrate?: number;
	/** How congested the output is, from 0 to 1, as OBS's status bar shows it. */
	congestion: number;
	frames: {
		/** Frames the stream output handled. */
		total: number;
		/** Frames the stream output dropped because the network could not keep up. */
		dropped: number;
		/** Frames OBS skipped since going live because the encoder could not keep up. */
		skipped: number;
	};
}

/** A native MoQ Source (the default) or a stock OBS Browser Source. */
export type Source = MoqSource | BrowserSource;

interface SourceOptions {
	/**
	 * The source's name in OBS. Defaults to `MoQ <broadcast>`, or `MoQ <host>` without a broadcast,
	 * never including the URL's path or query, which may carry credentials.
	 */
	name?: string;
	/**
	 * The scene to add it to: `"program"`, `"preview"` (requires Studio Mode), or `{ name }` for a literal scene name.
	 * Defaults to the preview scene while Studio Mode is on, else the scene on program.
	 */
	scene?: SceneTarget;
	/** New scene items default to hidden. Existing items keep their visibility if omitted. */
	enabled?: boolean;
	/** Replace a same-named source's settings across all scenes if its kind matches and add it to this scene if missing. */
	upsert?: boolean;
}

interface MoqSource extends SourceOptions {
	kind?: "moq";
	/** The relay URL. */
	url: string | URL;
	/** The broadcast path to play. Defaults to empty, the relay URL's own broadcast. */
	broadcast?: string;
	/** Optional bearer token for the relay, stored separately from the source URL. */
	token?: string;
}

interface BrowserSource extends SourceOptions {
	kind: "browser";
	/** The watch page origin. It is required so callers choose which origin receives the URL fragment. */
	page: string | URL;
	/** The HTTP(S) relay URL, including its project path segment. */
	url: string | URL;
	/** The broadcast path to play. */
	broadcast: string;
	/** Watch JWT. The page can read it from the Browser Source URL fragment. */
	token?: string;
	/** Browser viewport width. Defaults to 1920. */
	width?: number;
	/** Browser viewport height. Defaults to 1080. */
	height?: number;
	/** Route page audio to the OBS mixer. Defaults to true. */
	rerouteAudio?: boolean;
	/** Stop pulling while hidden. Defaults to true. */
	shutdown?: boolean;
}

/** The scene an added source targets. Objects address literal scene names. */
export type SceneTarget = "program" | "preview" | { name: string };

const VersionResponse = z.object({ obsVersion: z.string(), obsWebSocketVersion: z.string(), platform: z.string() });
const InputSettings = z.object({ inputKind: z.string(), inputSettings: z.record(z.string(), z.unknown()) });
const Screenshot = z.object({ imageData: z.string() });
const SourceActive = z.object({ videoShowing: z.boolean() });
const Scenes = z.object({
	scenes: z.array(z.object({ sceneName: z.string(), sceneUuid: z.optional(z.string()) })),
});
// By UUID where OBS has them (30 and newer), since another scene collection can reuse a name and an item id.
type SceneRef = { sceneUuid: string } | { sceneName: string };
type SceneItemRef = SceneRef & { sceneItemId: number };
const SceneItem = z.object({ sceneItemId: z.number() });
const SourceDefaults = z.object({ defaultInputSettings: z.object({ bearer_token: z.optional(z.string()) }) });
const InputKinds = z.object({ inputKinds: z.array(z.string()) });
const Profiles = z.object({ currentProfileName: z.string(), profiles: z.array(z.string()) });
const Parameter = z.object({
	parameterValue: z.nullable(z.string()),
	defaultParameterValue: z.optional(z.nullable(z.string())),
});
const VideoSettings = z.object({
	baseWidth: z.number(),
	baseHeight: z.number(),
	outputWidth: z.number(),
	outputHeight: z.number(),
	fpsNumerator: z.number(),
	fpsDenominator: z.number(),
});
const AudioSettings = z.object({ sampleRate: z.nullable(z.string()), channelSetup: z.nullable(z.string()) });
// Entries saved by older clients contain only the video settings.
const InheritedValue = z.extend(VideoSettings, { encoder: z.optional(z.string()), audio: z.optional(AudioSettings) });
const Inherited = z.object({ slotValue: z.nullable(z.record(z.string(), InheritedValue)) });
const Outputs = z.object({ outputs: z.array(z.object({ outputName: z.string(), outputActive: z.boolean() })) });
const StreamStatus = z.object({
	outputActive: z.boolean(),
	outputReconnecting: z.boolean(),
	outputCongestion: z.number(),
	outputBytes: z.number(),
	outputSkippedFrames: z.number(),
	outputTotalFrames: z.number(),
});
const ObsStats = z.object({ outputSkippedFrames: z.number() });
const ProgramScene = z.object({ currentProgramSceneName: z.string() });
const PreviewScene = z.object({ currentPreviewSceneName: z.string() });
// obs-websocket's RequestStatus::NotReady, which it answers while OBS switches scene collections.
const NOT_READY = 207;
// obs-websocket's RequestStatus::ResourceNotFound and ResourceAlreadyExists.
const NOT_FOUND = 600;
const ALREADY_EXISTS = 601;
// obs-websocket's RequestStatus::StudioModeNotActive.
const STUDIO_MODE_NOT_ACTIVE = 506;
const StudioMode = z.object({ studioModeEnabled: z.boolean() });
const StreamStateChanged = z.object({ outputActive: z.boolean(), outputState: z.string() });
const ProfileChanged = z.object({ profileName: z.string() });

const OUTPUT_STATES: Record<string, StreamState> = {
	OBS_WEBSOCKET_OUTPUT_STARTING: "starting",
	OBS_WEBSOCKET_OUTPUT_STARTED: "live",
	OBS_WEBSOCKET_OUTPUT_RECONNECTING: "reconnecting",
	OBS_WEBSOCKET_OUTPUT_RECONNECTED: "live",
	OBS_WEBSOCKET_OUTPUT_STOPPING: "stopping",
	OBS_WEBSOCKET_OUTPUT_STOPPED: "stopped",
};

/**
 * Connects to the OBS on this machine over its built-in WebSocket server.
 *
 * Throws a {@link ConnectError} whose `reason` says whether the browser was denied, nothing
 * answered, or OBS refused the password. The password stays in memory only.
 */
export async function connect(props: ConnectProps = {}): Promise<Obs> {
	const port = props.port ?? PORT;
	if (!Number.isInteger(port) || port < 1 || port > 65535) throw new RangeError(`invalid port: ${port}`);

	const session = await Session.connect(new URL(`ws://127.0.0.1:${port}`), props.password, props.signal);
	const cancel = () => session.close();
	props.signal?.addEventListener("abort", cancel, { once: true });
	try {
		props.signal?.throwIfAborted();
		const version = VersionResponse.parse(await session.request("GetVersion"));
		const kinds = InputKinds.parse(await session.request("GetInputKindList", { unversioned: true }));
		const status = StreamStatus.parse(await session.request("GetStreamStatus"));
		return makeObs(
			session,
			{ obs: version.obsVersion, websocket: version.obsWebSocketVersion },
			version.platform,
			kinds.inputKinds,
			status.outputActive ? (status.outputReconnecting ? "reconnecting" : "live") : "stopped",
		);
	} catch (error) {
		session.close();
		props.signal?.throwIfAborted();
		throw error;
	} finally {
		props.signal?.removeEventListener("abort", cancel);
	}
}

// Builds an `Obs` for `connect`, which the private constructor otherwise keeps out of reach.
let makeObs: (session: Session, version: Version, platform: string, inputKinds: string[], stream: StreamState) => Obs;

/** A connection to the OBS on this machine. */
export class Obs {
	#session: Session;
	#effect = new Effect();
	#stream: Signal<StreamState>;
	#stats = new Signal<Stats | undefined>(undefined);
	// OBS's skipped-frame count when the stream went live; kept through reconnects.
	#skippedBase: number | undefined;
	// Each configure runs whole: they all write to whichever profile is current.
	#configuring: Promise<unknown> = Promise.resolve();
	#configuringCount = 0;

	/** The OBS and obs-websocket versions. */
	readonly version: Version;
	/** Whether OBS loaded the MoQ plugin, required for native MoQ sources and destinations. */
	readonly plugin: boolean;
	readonly #browser: boolean;
	readonly #macos: boolean;
	// Whether OBS's browser engine draws, shared by every call. Once known, it cannot change until OBS restarts.
	#engine: Promise<boolean | undefined> | undefined;
	// The check's page while it is in OBS.
	#probe: SceneItemRef | undefined;
	/** The stream output's state, following OBS as it changes. */
	readonly stream: Getter<StreamState>;
	/** The stream's counters, refreshed every second while it runs, `undefined` otherwise. */
	readonly stats: Getter<Stats | undefined>;
	/** Settles with `null` after {@link close}, or the error that ended the connection, such as OBS quitting. */
	readonly closed: GetPromise<Error | null>;

	static {
		makeObs = (...args) => new Obs(...args);
	}

	private constructor(
		session: Session,
		version: Version,
		platform: string,
		inputKinds: string[],
		stream: StreamState,
	) {
		this.#session = session;
		this.version = version;
		this.plugin = inputKinds.includes("moq_source");
		this.#browser = inputKinds.includes("browser_source");
		this.#macos = platform === "macos";
		this.#stream = new Signal(stream);
		this.stream = this.#stream;
		this.stats = this.#stats;
		this.closed = session.closed;

		this.#effect.cleanup(
			session.on("StreamStateChanged", (data) => {
				const event = StreamStateChanged.safeParse(data);
				if (!event.success) return;
				const { outputState, outputActive } = event.data;
				this.#stream.set(OUTPUT_STATES[outputState] ?? (outputActive ? "live" : "stopped"));
			}),
		);
		this.#effect.run((effect) => this.#poll(effect));
		void session.closed.then(() => this.#effect.close());
	}

	/**
	 * Puts `config.destination` in a dedicated profile and tunes it for low latency, switching
	 * OBS to that profile. The user's other profiles keep their service and settings.
	 *
	 * Refuses while any OBS output runs, since switching profiles resets them. Calls made before
	 * an earlier one settles wait for it.
	 */
	configure(config: Config): Promise<Configured> {
		try {
			validateConfig(config);
		} catch (error) {
			return Promise.reject(error);
		}
		this.#configuringCount++;
		const run = this.#configuring.then(() => this.#configure(config));
		const settled = run.finally(() => this.#configuringCount--);
		this.#configuring = settled.catch(() => {});
		return settled;
	}

	async #configure(config: Config): Promise<Configured> {
		const destination = config.destination;
		const multitrack = destination.kind === "rtmp" ? destination.multitrack : undefined;
		const renditions = destination.kind === "moq" ? (destination.renditions ?? 1) : 1;
		if (destination.kind === "moq") {
			validateBroadcast(destination.broadcast);
			this.#requirePlugin();
		}
		const fps = config.video?.fps;
		const videoKbps = kbps(config.video?.bitrate, MIN_VIDEO_BPS);
		const audioKbps = kbps(config.audio?.bitrate, MIN_AUDIO_BPS);
		const size = config.video?.size;

		const active = Outputs.parse(await this.#session.request("GetOutputList")).outputs.filter(
			(o) => o.outputActive,
		);
		if (active.length > 0) {
			throw new Error(
				`stop OBS's running outputs first: ${active.map((o) => outputName(o.outputName)).join(", ")}`,
			);
		}

		const profile = config.profile ?? PROFILE;
		const before = Profiles.parse(await this.#session.request("GetProfileList"));
		const created = !before.profiles.includes(profile);
		// A new profile's canvas is the monitor's, but the scene collection was laid out on this one.
		// A creation the connection dropped before its settings were applied left the copy in INHERITED.
		const pending = Inherited.parse(await this.#session.request("GetPersistentData", INHERITED)).slotValue ?? {};
		let inherited = pending[profile];
		if (created) {
			const video = VideoSettings.parse(await this.#session.request("GetVideoSettings"));
			const sides = [video.baseWidth, video.baseHeight];
			if (!size) sides.push(video.outputWidth, video.outputHeight);
			if (!sides.every(fits)) {
				throw new Error(
					`OBS's video is larger than obs-websocket can copy into a new profile (${MAX_SIDE} per side); create "${profile}" in OBS's Profile menu`,
				);
			}
			inherited = {
				...video,
				encoder: (await this.#parameter(...ENCODER)) || "x264",
				audio: await this.#audio(),
			};
			await this.#setInherited({ ...pending, [profile]: inherited });
			await this.#activate(profile, () => this.#session.request("CreateProfile", { profileName: profile }));
		} else {
			const switched = before.currentProfileName !== profile;
			if (switched) await this.#switch(profile);
			try {
				if (await this.#parameter("Auth", "Type")) {
					throw new Error(
						`profile "${profile}" has a connected streaming account; disconnect the streaming account or use a separate profile`,
					);
				}
			} catch (error) {
				if (switched) await this.#switch(before.currentProfileName);
				throw error;
			}
		}
		if (inherited?.audio) await this.#setAudio(inherited.audio);

		// SetVideoSettings resets OBS's video, which leaves the simulcast layers on the old video
		// until the outputs are rebuilt: OBS 32.2.2 then sends no frames and crashes on stop.
		// So change it only when it differs, and reload the profile after when layers exist.
		const current = VideoSettings.parse(await this.#session.request("GetVideoSettings"));
		const base = inherited ?? current;
		const video: z.infer<typeof VideoSettings> = {
			baseWidth: base.baseWidth,
			baseHeight: base.baseHeight,
			outputWidth: size?.width ?? base.outputWidth,
			outputHeight: size?.height ?? base.outputHeight,
			fpsNumerator: fps ?? base.fpsNumerator,
			fpsDenominator: fps === undefined ? base.fpsDenominator : 1,
		};
		// obs-websocket sets each pair only when given, and checks the given ones against its limits.
		const pairs = [
			["baseWidth", "baseHeight"],
			["outputWidth", "outputHeight"],
			["fpsNumerator", "fpsDenominator"],
		] as const;
		const change = Object.fromEntries(
			pairs
				.filter((pair) => pair.some((key) => video[key] !== current[key]))
				.flatMap((pair) => pair.map((key) => [key, video[key]])),
		);
		const changed = Object.keys(change).length > 0;

		// OBS reads these when it builds its outputs, which only a profile load does.
		const reload: [string, string, string][] = [
			["Output", "Mode", "Simple"],
			["Stream1", "WHIPSimulcastTotalLayers", destination.kind === "whip" ? "1" : String(renditions)],
			["Stream1", "EnableMultitrackVideo", multitrack ? "true" : "false"],
			["Stream1", "MultitrackVideoConfigOverrideEnabled", multitrack ? "true" : "false"],
		];
		if (destination.kind === "whip") reload.push(["SimpleOutput", "StreamAudioEncoder", "opus"]);
		if (destination.kind === "rtmp") reload.push(["SimpleOutput", "StreamAudioEncoder", "aac"]);
		if (multitrack) {
			reload.push([
				"Stream1",
				"MultitrackVideoConfigOverride",
				JSON.stringify({ text: JSON.stringify(multitrack) }),
			]);
		}
		let stale = Boolean(multitrack) || (changed && renditions > 1);
		if (!multitrack && (await this.#parameter("Stream1", "MultitrackVideoConfigOverride")) !== null)
			reload.push(["Stream1", "MultitrackVideoConfigOverride", ""]);
		if (inherited?.encoder && inherited.encoder !== ((await this.#parameter(...ENCODER)) || "x264")) {
			reload.push([...ENCODER, inherited.encoder]);
			stale = true;
		}
		for (const [category, name, value] of reload) {
			stale ||= (await this.#parameter(category, name)) !== value;
		}
		// Set until a reload finishes, so a retry after a dropped connection still reloads.
		stale ||= (await this.#parameter(...PENDING)) !== null;

		// RTMP relies on these x264 options. Refresh them on MoQ too. OBS merges
		// settings on a reused encoder, and x264 applies options after the service's
		// plain keys, so a keyint from a previous frame rate could otherwise win.
		const keyint = Math.round((2 * video.fpsNumerator) / video.fpsDenominator);
		const options = `tune=zerolatency bframes=0 rc-lookahead=0 sync-lookahead=0 sliced-threads=1 mbtree=0 keyint=${keyint}`;
		const live: [string, string, string][] = [
			// A stream delay holds every frame back by its length, and OBS applies it per start.
			["Output", "DelayEnable", "false"],
			["SimpleOutput", "UseAdvanced", "true"],
			["SimpleOutput", "x264Settings", options],
		];
		if (videoKbps !== undefined) live.push(["SimpleOutput", "VBitrate", String(videoKbps)]);
		if (audioKbps !== undefined) live.push(["SimpleOutput", "ABitrate", String(audioKbps)]);

		if (stale) await this.#setParameter(...PENDING, "true");

		if (destination.kind === "moq") {
			await this.#session.request("SetStreamServiceSettings", {
				streamServiceType: "moq_service",
				// OBS merges into a service of the same type, so clear a token a previous run left.
				streamServiceSettings: {
					server: String(destination.url),
					key: destination.broadcast,
					bearer_token: destination.token ?? "",
					insecure_tls: false,
					insecure_tls_origin: "",
					keylog: false,
					protocol_version: "",
				},
			});
		} else if (destination.kind === "rtmp") {
			await this.#session.request("SetStreamServiceSettings", {
				streamServiceType: "rtmp_custom",
				streamServiceSettings: { server: String(destination.server), key: destination.key, use_auth: false },
			});
		} else {
			await this.#session.request("SetStreamServiceSettings", {
				streamServiceType: "whip_custom",
				streamServiceSettings: { server: String(destination.url), bearer_token: destination.token ?? "" },
			});
		}
		if (changed) await this.#session.request("SetVideoSettings", change);
		for (const [category, name, value] of [...reload, ...live]) {
			if (name === "MultitrackVideoConfigOverride" && !multitrack) {
				await this.#setParameter(category, name, null);
			} else await this.#setParameter(category, name, value);
		}
		if (inherited) {
			const { [profile]: _, ...rest } = pending;
			await this.#setInherited(rest);
		}

		if (stale) {
			const other =
				before.currentProfileName !== profile
					? before.currentProfileName
					: before.profiles.find((p) => p !== profile);
			await this.#reload(profile, other);
			await this.#setParameter(...PENDING, null);
		}

		const encoder = (await this.#parameter(...ENCODER)) || "x264";
		return multitrack
			? { profile, ignored: [] }
			: { profile, encoder, ignored: ignored(destination.kind, encoder) };
	}

	/** Starts streaming and resolves once OBS is live, or rejects if the output stops first. */
	async start(): Promise<void> {
		if (this.#configuringCount > 0) throw new Error("cannot start/stop while configure() is in progress");
		await this.#transition("StartStream", "STARTED");
	}

	/** Stops streaming and resolves once the output has stopped. */
	async stop(): Promise<void> {
		if (this.#configuringCount > 0) throw new Error("cannot start/stop while configure() is in progress");
		await this.#transition("StopStream", "STOPPED");
	}

	/**
	 * Adds a native MoQ or Browser Source to a scene. New items default to hidden.
	 *
	 * On macOS, rejects with a {@link BrowserStallError} when OBS's browser engine never started. The Browser
	 * Source stays in OBS and plays after OBS is quit and reopened, so adding it again needs `upsert: true`.
	 * Checking puts a small page outside the canvas of the scene being shown, so it is skipped while OBS streams,
	 * records or runs any other output: a source added then can still be blank.
	 */
	async addSource(source: Source): Promise<void> {
		validateSource(source);
		const inputSettings =
			source.kind === "browser"
				? browserSettings(source)
				: { url: String(source.url), broadcast: source.broadcast ?? "", bearer_token: source.token ?? "" };
		const inputName = await this.#place(source, inputSettings);
		if (source.kind === "browser" && this.#macos && (await this.#engineDraws()) === false)
			throw new BrowserStallError(inputName);
	}

	// OBS on macOS never starts its browser engine when the first Browser Source since launch comes from
	// obs-websocket (https://github.com/moq-dev/obs/issues/250). Loading a saved one does start it, so check only
	// once the guest is in place.
	#engineDraws(): Promise<boolean | undefined> {
		if (!this.#engine) {
			const check = this.#checkEngine();
			this.#engine = check;
			const forget = () => {
				this.#engine = undefined;
			};
			// Only an answer is worth keeping, so let the next call try again.
			check.then((draws) => draws ?? forget(), forget);
		}
		return this.#engine;
	}

	// Whether a page draws within PROBE_TIMEOUT, or undefined when OBS is live or changed what it shows meanwhile.
	// A guest cannot tell: it is transparent until video arrives.
	async #checkEngine(): Promise<boolean | undefined> {
		const ended = new AbortController();
		const disposes = PROBE_ENDS.map((type) => this.#session.on(type, () => ended.abort()));
		try {
			if (await this.#outputActive()) return undefined;
			// In Studio Mode the preview: the program shows a copy of its scene, which a new item does not join.
			const sceneName = await this.#scene(undefined);
			const scene = (await this.#scenes()).find((scene) => scene.sceneName === sceneName);
			if (!scene || ended.signal.aborted) return undefined;
			const item = { ...sceneRef(scene), sceneItemId: await this.#createProbe(sceneRef(scene)) };
			this.#probe = item;
			let draws: boolean | undefined;
			let removed = false;
			try {
				draws = await this.#watchProbe(item, ended.signal);
			} catch (error) {
				// The user, another client's check, or a switch of scene collection took the page away.
				if (!isGone(error)) throw error;
			} finally {
				removed = await this.#removeItem(item);
				this.#probe = undefined;
			}
			// Another client's page may have stood in for this one, so its silence does not count.
			return draws === false && !removed ? undefined : draws;
		} finally {
			for (const dispose of disposes) dispose();
		}
	}

	async #watchProbe(item: SceneItemRef, ended: AbortSignal): Promise<boolean | undefined> {
		// Moved before it is enabled, so it never shows inside the canvas.
		await this.#session.request("SetSceneItemTransform", { ...item, sceneItemTransform: PROBE_POSITION });
		if (ended.aborted) return undefined;
		await this.#session.request("SetSceneItemEnabled", { ...item, sceneItemEnabled: true });
		const deadline = now().saturatingAdd(PROBE_TIMEOUT);
		const wake = AbortSignal.any([ended, this.#effect.abort]);
		for (;;) {
			const last = now().ge(deadline);
			if (await this.#probeDrawn()) return true;
			// Not every output or reason to stop showing has an event.
			const { videoShowing } = SourceActive.parse(
				await this.#session.request("GetSourceActive", { sourceName: PROBE }),
			);
			if (!videoShowing || (await this.#outputActive()) || ended.aborted) return undefined;
			if (last) return false;
			// Closing the connection ends the wait, and then the next request rejects.
			await sleep(PROBE_POLL, { signal: wake }).catch(() => {});
			if (ended.aborted) return undefined;
		}
	}

	async #outputActive(): Promise<boolean> {
		const { outputs } = Outputs.parse(await this.#session.request("GetOutputList"));
		return outputs.some((output) => output.outputActive);
	}

	// Creates the probe, still disabled, and returns its scene item.
	async #createProbe(scene: SceneRef): Promise<number> {
		const deadline = now().saturatingAdd(PROBE_TIMEOUT);
		for (;;) {
			try {
				const response = await this.#session.request("CreateInput", {
					...scene,
					inputName: PROBE,
					inputKind: "browser_source",
					inputSettings: PROBE_SETTINGS,
					sceneItemEnabled: false,
				});
				return SceneItem.parse(response).sceneItemId;
			} catch (error) {
				const taken = error instanceof RequestError && error.code === ALREADY_EXISTS;
				if (!taken || now().ge(deadline)) throw error;
			}
			await this.#removeLeftover();
			// OBS frees the name on a later frame, about 3 ms after it replies.
			await sleep(PROBE_POLL, { signal: this.#effect.abort }).catch(() => {});
		}
	}

	// Removes a probe that a dropped connection left in any scene.
	async #removeLeftover() {
		let response: unknown;
		try {
			response = await this.#session.request("GetInputSettings", { inputName: PROBE });
		} catch (error) {
			// Another client's check finished in between.
			if (error instanceof RequestError && error.code === NOT_FOUND) return;
			throw error;
		}
		const { inputKind, inputSettings } = InputSettings.parse(response);
		if (inputKind !== "browser_source" || inputSettings.url !== PROBE_SETTINGS.url)
			throw new Error(`rename the OBS source "${PROBE}": checking OBS's browser engine needs that name`);
		for (const scene of (await this.#scenes()).map(sceneRef)) {
			try {
				const { sceneItemId } = SceneItem.parse(
					await this.#session.request("GetSceneItemId", { ...scene, sourceName: PROBE }),
				);
				await this.#removeItem({ ...scene, sceneItemId });
			} catch (error) {
				if (!(error instanceof RequestError && error.code === NOT_FOUND)) throw error;
			}
		}
	}

	async #scenes() {
		return Scenes.parse(await this.#session.request("GetSceneList")).scenes;
	}

	// Returns whether the item was there to remove. OBS saves the old collection as it starts to switch, before a
	// client can remove anything, so a check cut short by that leaves its page there for a later check to clear.
	//
	// OBS frees a source with its last scene item. RemoveInput instead waits for the scene to be drawn, which
	// keeps the name taken in a scene that is not showing, and OBS 33.1.0 crashed on quit with one left like that.
	async #removeItem(item: SceneItemRef): Promise<boolean> {
		try {
			await this.#session.request("RemoveSceneItem", item);
			return true;
		} catch (error) {
			if (!isGone(error)) throw error;
			return false;
		}
	}

	async #probeDrawn(): Promise<boolean> {
		const { imageData } = Screenshot.parse(
			await this.#session.request("GetSourceScreenshot", {
				sourceName: PROBE,
				imageFormat: "ppm",
				imageWidth: PROBE_SIDE,
				imageHeight: PROBE_SIDE,
			}),
		);
		// A PPM ends with its last pixel's red, green and blue bytes. An undrawn source is black.
		const [red, green, blue] = Array.from(atob(imageData.slice(imageData.indexOf(",") + 1)).slice(-3), (byte) =>
			byte.charCodeAt(0),
		);
		return red > 128 && green < 128 && blue > 128;
	}

	// Puts the source in its scene and returns its name.
	async #place(source: Source, inputSettings: Record<string, unknown>): Promise<string> {
		const broadcast = source.broadcast ?? "";
		const browser = source.kind === "browser";
		const inputKind = browser ? "browser_source" : "moq_source";
		if (browser) {
			if (!this.#browser)
				throw new Error(
					"OBS Browser Source (browser_source) is unavailable. Install OBS with browser support.",
				);
		} else {
			this.#requirePlugin();
			if (source.token !== undefined) {
				const defaults = SourceDefaults.parse(
					await this.#session.request("GetInputDefaultSettings", { inputKind }),
				);
				if (defaults.defaultInputSettings.bearer_token === undefined)
					throw new Error("Update the MoQ Source plugin to use a bearer token");
			}
		}
		const sceneName = await this.#scene(source.scene);
		// The host alone: a relay URL's path or query may carry a token, and names show in screenshots.
		const inputName =
			source.name ?? (broadcast ? `MoQ ${broadcast}` : `MoQ ${URL.parse(source.url)?.host ?? ""}`.trimEnd());
		try {
			await this.#session.request("CreateInput", {
				sceneName,
				inputName,
				inputKind,
				inputSettings,
				sceneItemEnabled: source.enabled ?? false,
			});
			return inputName;
		} catch (error) {
			if (!(source.upsert && error instanceof RequestError && error.code === ALREADY_EXISTS)) throw error;
		}

		// Names and settings are shared across scenes. Visibility belongs to the scene item.
		const existing = InputSettings.parse(await this.#session.request("GetInputSettings", { inputName }));
		if (existing.inputKind !== inputKind)
			throw new Error(`refusing to overwrite non-${browser ? "Browser" : "MoQ"} source "${inputName}"`);
		await this.#session.request("SetInputSettings", { inputName, inputSettings, overlay: false });

		const item = { sceneName, sourceName: inputName };
		let sceneItemId: number;
		try {
			sceneItemId = SceneItem.parse(await this.#session.request("GetSceneItemId", item)).sceneItemId;
		} catch (error) {
			if (!(error instanceof RequestError && error.code === NOT_FOUND)) throw error;
			await this.#session.request("CreateSceneItem", { ...item, sceneItemEnabled: source.enabled ?? false });
			return inputName;
		}
		if (source.enabled !== undefined) {
			await this.#session.request("SetSceneItemEnabled", {
				sceneName,
				sceneItemId,
				sceneItemEnabled: source.enabled,
			});
		}
		return inputName;
	}

	async #scene(scene: SceneTarget | undefined): Promise<string> {
		validateScene(scene);
		if (scene && typeof scene === "object") {
			return scene.name;
		}
		if (scene !== "program") {
			const { studioModeEnabled } = StudioMode.parse(await this.#session.request("GetStudioModeEnabled"));
			if (studioModeEnabled) {
				try {
					return PreviewScene.parse(await this.#session.request("GetCurrentPreviewScene"))
						.currentPreviewSceneName;
				} catch (error) {
					// Studio Mode turned off since the check; only an explicit "preview" must fail.
					if (
						scene === "preview" ||
						!(error instanceof RequestError && error.code === STUDIO_MODE_NOT_ACTIVE)
					)
						throw error;
				}
			} else if (scene === "preview")
				throw new Error("Turn on Studio Mode in OBS to add a source to the preview scene");
		}
		return ProgramScene.parse(await this.#session.request("GetCurrentProgramScene")).currentProgramSceneName;
	}

	/** Closes the connection; OBS keeps running and keeps streaming if it was. */
	close(): void {
		// The socket sends what is queued before it closes, but no reply will come.
		if (this.#probe) this.#session.request("RemoveSceneItem", this.#probe).catch(() => {});
		this.#effect.close();
		this.#session.close();
	}

	#requirePlugin() {
		if (this.plugin) return;
		// libobs masks off the patch version when checking module compatibility.
		const [major, minor] = majorMinor(PLUGIN_OBS);
		const [installedMajor, installedMinor] = majorMinor(this.version.obs);
		const older = installedMajor < major || (installedMajor === major && installedMinor < minor);
		throw new Error(
			older
				? `the MoQ plugin is not loaded: it needs OBS ${major}.${minor} or newer, and this is OBS ${this.version.obs}`
				: "the MoQ plugin is not loaded: install it as https://github.com/moq-dev/obs/blob/main/plugin/README.md#install describes",
		);
	}

	async #setParameter(parameterCategory: string, parameterName: string, parameterValue: string | null) {
		await this.#session.request("SetProfileParameter", { parameterCategory, parameterName, parameterValue });
	}

	async #setInherited(slotValue: Record<string, z.infer<typeof InheritedValue>>) {
		await this.#session.request("SetPersistentData", { ...INHERITED, slotValue });
	}

	async #parameter(parameterCategory: string, parameterName: string): Promise<string | null> {
		const response = await this.#session.request("GetProfileParameter", { parameterCategory, parameterName });
		const parameter = Parameter.parse(response);
		return parameter.parameterValue ?? parameter.defaultParameterValue ?? null;
	}

	// OBS prompts for a restart when switching between profiles with different audio formats.
	async #audio() {
		return {
			sampleRate: await this.#parameter("Audio", "SampleRate"),
			channelSetup: await this.#parameter("Audio", "ChannelSetup"),
		};
	}

	async #setAudio({ sampleRate, channelSetup }: z.infer<typeof AudioSettings>) {
		if (sampleRate !== null) await this.#setParameter("Audio", "SampleRate", sampleRate);
		if (channelSetup !== null) await this.#setParameter("Audio", "ChannelSetup", channelSetup);
	}

	#switch(profileName: string) {
		return this.#activate(profileName, () => this.#session.request("SetCurrentProfile", { profileName }));
	}

	async #reload(profile: string, other?: string) {
		if (other !== undefined) {
			await this.#switch(other);
			await this.#switch(profile);
			return;
		}

		const audio = await this.#audio();
		const scratch = `__moq_reload_${crypto.randomUUID()}`;
		let created = false;
		try {
			await this.#activate(scratch, async () => {
				await this.#session.request("CreateProfile", { profileName: scratch });
				created = true;
			});
		} finally {
			// Creation can succeed even if we missed its event. Only clean up our own profile.
			if (created) await this.#restore(profile, scratch, audio);
		}
	}

	async #restore(profile: string, scratch: string, audio: z.infer<typeof AudioSettings>) {
		try {
			const { currentProfileName } = Profiles.parse(await this.#session.request("GetProfileList"));
			if (currentProfileName === scratch) {
				await this.#setAudio(audio);
				await this.#switch(profile);
			} else if (currentProfileName !== profile) {
				throw new Error("OBS changed profiles during reload");
			}
		} finally {
			const { currentProfileName, profiles } = Profiles.parse(await this.#session.request("GetProfileList"));
			if (currentProfileName !== scratch && profiles.includes(scratch)) {
				await this.#session.request("RemoveProfile", { profileName: scratch });
			}
		}
	}

	// Runs `request` and waits for OBS to finish switching to `profile`, which it does after replying.
	async #activate(profile: string, request: () => Promise<unknown>) {
		const { promise, resolve } = Promise.withResolvers<void>();
		const dispose = this.#session.on("CurrentProfileChanged", (data) => {
			if (ProfileChanged.safeParse(data).data?.profileName === profile) resolve();
		});
		try {
			await request();
			const done = await timeout(SWITCH_TIMEOUT, race([promise.then(() => true as const), this.closed]));
			if (done !== true) throw done ?? new Error("the OBS connection is closed");
		} finally {
			dispose();
		}
	}

	// Resolves on the output state event `target`; follows the events rather than `stream`, which
	// coalesces a quick STARTING then STOPPED back into the value it started at.
	async #transition(request: string, target: "STARTED" | "STOPPED") {
		const { promise, resolve, reject } = Promise.withResolvers<void>();
		// A STOPPED event can reject this while the request is in flight, or after the connection
		// closing has already settled the race; either way the error reaches the caller elsewhere.
		promise.catch(() => {});
		const dispose = this.#session.on("StreamStateChanged", (data) => {
			const state = StreamStateChanged.safeParse(data).data?.outputState;
			if (state === `OBS_WEBSOCKET_OUTPUT_${target}`) resolve();
			else if (state === "OBS_WEBSOCKET_OUTPUT_STOPPED") {
				reject(new Error("OBS stopped the stream before it went live; see the OBS log"));
			}
		});
		const abort = new AbortController();
		try {
			await this.#session.request(request);
			const waits: PromiseLike<true | "timeout" | Error | null>[] = [
				promise.then(() => true as const),
				this.closed,
			];
			if (target === "STARTED") {
				waits.push(sleep(START_TIMEOUT, { signal: abort.signal }).then(() => "timeout" as const));
			}
			let done = await race(waits);
			if (done === "timeout") {
				await this.#startTimedOut();
				done = await race([waits[0], this.closed]);
			}
			if (done !== true) throw done ?? new Error("the OBS connection is closed");
		} finally {
			abort.abort();
			dispose();
		}
	}

	// OBS sends no event when a start fails before connecting, so ask whether the output runs.
	// One that does is capturing ahead of its connection, as a stream delay does, and the
	// connection's own event settles it.
	async #startTimedOut() {
		const status = StreamStatus.parse(await this.#session.request("GetStreamStatus"));
		if (status.outputActive) return;
		// A start still connecting corrects this with its own event.
		this.#stream.set("stopped");
		throw new Error(`OBS did not go live within ${START_TIMEOUT.asSecs()} s; see OBS for the error`);
	}

	#poll(effect: Effect) {
		const state = effect.get(this.#stream);
		if (state !== "live" && state !== "reconnecting") {
			this.#stats.set(undefined);
			this.#skippedBase = undefined;
			return;
		}

		const abort = effect.abort;
		effect.spawn(async () => {
			let previous: { bytes: number; at: ReturnType<typeof now> } | undefined;
			while (!abort.aborted) {
				// Finish both requests before polling again so a failing RPC cannot
				// pile up requests behind a slow one.
				const [stream, stats] = await Promise.allSettled([
					this.#session.request("GetStreamStatus").then((data) => StreamStatus.parse(data)),
					this.#session.request("GetStats").then((data) => ObsStats.parse(data)),
				]);
				if (abort.aborted) return;

				if (stream.status === "fulfilled" && stats.status === "fulfilled") {
					const status = stream.value;
					const obs = stats.value;
					const at = now();
					this.#skippedBase ??= obs.outputSkippedFrames;
					// The byte count restarts when OBS reconnects the output.
					const sent =
						previous && status.outputBytes >= previous.bytes
							? status.outputBytes - previous.bytes
							: undefined;
					const seconds = previous ? at.since(previous.at).asSecs() : 0;
					this.#stats.set({
						bytes: status.outputBytes,
						// Absent rather than `undefined` until a sample pair exists, so `"bitrate" in stats` narrows.
						...(sent !== undefined && seconds > 0 ? { bitrate: (sent * 8) / seconds } : {}),
						congestion: status.outputCongestion,
						frames: {
							total: status.outputTotalFrames,
							dropped: status.outputSkippedFrames,
							skipped: obs.outputSkippedFrames - this.#skippedBase,
						},
					});
					previous = { bytes: status.outputBytes, at };
				} else {
					this.#stats.set(undefined);
					previous = undefined;
				}
				await sleep(POLL, { signal: abort }).catch(() => {});
			}
		});
	}
}

function sceneRef(scene: { sceneName: string; sceneUuid?: string }): SceneRef {
	return scene.sceneUuid === undefined ? { sceneName: scene.sceneName } : { sceneUuid: scene.sceneUuid };
}

// Whether a request failed because its scene, item or source is no longer there.
function isGone(error: unknown): boolean {
	return error instanceof RequestError && (error.code === NOT_FOUND || error.code === NOT_READY);
}

const RELAY_SCHEMES = ["http:", "https:", "ws:", "wss:", "moqt:", "moql:", "tcp:", "tls:", "unix:"];
const NETWORK_RELAY_SCHEMES = RELAY_SCHEMES.filter((scheme) => scheme !== "unix:");

function validateConfig(config: Config) {
	if (config.profile !== undefined && config.profile.trim() === "") {
		throw new RangeError("profile name must not be blank");
	}
	const destination = config.destination;
	if (destination.kind === "moq") {
		const renditions = destination.renditions ?? 1;
		if (!Number.isInteger(renditions) || renditions < 1 || renditions > MAX_RENDITIONS) {
			throw new RangeError(`invalid rendition count: ${renditions}, must be 1 to ${MAX_RENDITIONS}`);
		}
		validateRelayUrl(destination.url, destination.token);
		validateBroadcast(destination.broadcast);
	} else if (destination.kind === "rtmp") {
		validateRtmpServer(destination.server);
		if (destination.multitrack !== undefined) validateMultitrack(destination.multitrack, config);
	} else if (destination.kind === "whip") {
		validateWhipUrl(destination.url, destination.token);
	} else {
		throw new RangeError(`unsupported destination kind: ${String((destination as { kind?: unknown }).kind)}`);
	}
	const fps = config.video?.fps;
	if (fps !== undefined && (!Number.isInteger(fps) || fps < 1)) throw new RangeError(`invalid fps: ${fps}`);
	kbps(config.video?.bitrate, MIN_VIDEO_BPS);
	kbps(config.audio?.bitrate, MIN_AUDIO_BPS);
	const size = config.video?.size;
	if (size && !(fits(size.width) && fits(size.height))) {
		throw new RangeError(
			`invalid size: ${size.width}x${size.height}, each side must be ${MIN_SIDE} to ${MAX_SIDE}`,
		);
	}
}

function validateMultitrack(multitrack: unknown, config: Config) {
	if (!isPlainObject(multitrack)) throw new RangeError("multitrack must be a plain object");
	if (
		config.video?.size !== undefined ||
		config.video?.bitrate !== undefined ||
		config.audio?.bitrate !== undefined
	) {
		throw new RangeError("video size and bitrate and audio bitrate cannot be set with multitrack");
	}
	let serialized: string;
	try {
		serialized = JSON.stringify(multitrack);
	} catch {
		throw new RangeError("multitrack must be JSON-serializable");
	}
	if (serialized === undefined) throw new RangeError("multitrack must be JSON-serializable");

	const value = multitrack as Record<string, unknown>;
	if (value.status !== undefined && value.status !== null && typeof value.status === "object") {
		if ((value.status as Record<string, unknown>).result === "error")
			throw new RangeError("multitrack status is error");
	}
	const encoders = value.encoder_configurations;
	if (
		!Array.isArray(encoders) ||
		encoders.length < 1 ||
		encoders.length > MAX_RENDITIONS ||
		!encoders.every(isPlainObject)
	) {
		throw new RangeError("multitrack encoder_configurations must contain 1 to 10 objects");
	}
	const audio = value.audio_configurations;
	if (
		!isPlainObject(audio) ||
		!Array.isArray(audio.live) ||
		audio.live.length === 0 ||
		!audio.live.every(isPlainObject)
	) {
		throw new RangeError("multitrack audio_configurations.live must be a nonempty array of objects");
	}
	const endpoints = value.ingest_endpoints;
	if (endpoints !== undefined) {
		if (!Array.isArray(endpoints) || !endpoints.every(isPlainObject))
			throw new RangeError("invalid multitrack ingest_endpoints");
		for (const endpoint of endpoints) {
			const authentication = endpoint.authentication;
			if (authentication !== undefined && authentication !== null && authentication !== "")
				throw new RangeError("multitrack ingest endpoints must not contain authentication");
			const raw = endpoint.url_template;
			if (typeof raw !== "string") throw new RangeError("invalid multitrack ingest endpoint URL");
			let url: URL;
			try {
				url = new URL(raw);
			} catch {
				throw new RangeError("invalid multitrack ingest endpoint URL");
			}
			if (url.username || url.password || url.search || url.hash || /\/\/[^/?#]*@/.test(raw))
				throw new RangeError("multitrack ingest endpoints must not contain URL credentials");
		}
	}
}

function isPlainObject(value: unknown): value is Record<string, unknown> {
	if (typeof value !== "object" || value === null || Array.isArray(value)) return false;
	const prototype = Object.getPrototypeOf(value);
	return prototype === Object.prototype || prototype === null;
}

function validateSource(source: Source) {
	if (source.kind !== "browser") {
		if (source.kind !== undefined && source.kind !== "moq") throw new RangeError("unsupported source kind");
		validateRelayUrl(source.url, source.token);
	}
	validateBroadcast(source.broadcast ?? "");
	if (source.name !== undefined && source.name.trim() === "") throw new RangeError("source name must not be blank");
	validateScene(source.scene);
}

function validateScene(scene: unknown): asserts scene is SceneTarget | undefined {
	if (scene === undefined || scene === "program" || scene === "preview") return;
	if (
		typeof scene === "object" &&
		scene !== null &&
		!Array.isArray(scene) &&
		"name" in scene &&
		typeof scene.name === "string" &&
		scene.name.trim() !== ""
	)
		return;
	throw new RangeError("invalid scene target");
}

function browserEndpoint(value: string | URL, field: "page" | "relay"): URL {
	// URL parsing can silently strip whitespace and empty userinfo.
	if (typeof value === "string" && (/[\s\\]/.test(value) || !/^https?:\/\/[^/@?#]+(?:\/|$)/i.test(value)))
		throw new RangeError(`${field} URL requires an HTTP(S) origin without credentials or whitespace`);
	const url = URL.parse(value);
	const loopback = url?.protocol === "http:" && ["localhost", "127.0.0.1", "[::1]"].includes(url.hostname);
	if (!url || (url.protocol !== "https:" && !loopback))
		throw new RangeError(`${field} URL must use HTTPS or loopback HTTP`);
	// search and hash alone miss empty delimiters.
	if (url.username || url.password || /[?#]/.test(url.href))
		throw new RangeError(`${field} URL must not contain credentials, query or fragment`);
	return url;
}

function browserSettings(source: BrowserSource) {
	const { broadcast, token, width = 1920, height = 1080, rerouteAudio = true, shutdown = true } = source;
	const page = browserEndpoint(source.page, "page");
	if (page.pathname !== "/") throw new RangeError("page must be a watch page origin without a path");
	const relay = browserEndpoint(source.url, "relay");
	if (token !== undefined) {
		if (typeof token !== "string" || !token || token.trim() !== token)
			throw new RangeError("token must not be blank or padded");
		if (relay.protocol !== "https:") throw new RangeError("Bearer token requires a secure relay URL");
	}
	if (!broadcast || broadcast.split("/").some((part) => part === "." || part === ".."))
		throw new RangeError("browser broadcast requires a path without whitespace or dot segments");
	if (!fits(width) || !fits(height))
		throw new RangeError(`invalid browser size: each side must be ${MIN_SIDE} to ${MAX_SIDE}`);
	if (typeof rerouteAudio !== "boolean" || typeof shutdown !== "boolean")
		throw new RangeError("rerouteAudio and shutdown must be booleans");

	// The watch page appends the project to ?relay= after decoding the first path segment.
	const prefix = relay.pathname.slice(1).split("/");
	while (prefix.at(-1) === "") prefix.pop();
	const rawProject = prefix.pop();
	if (!rawProject || prefix.includes(""))
		throw new RangeError("relay URL requires a project and no empty path segments");
	let project: string;
	try {
		project = decodeURIComponent(rawProject);
	} catch {
		throw new RangeError("invalid percent encoding in relay project");
	}
	const relayBase = prefix.length ? `${relay.origin}/${prefix.join("/")}` : relay.origin;
	const path = [project, ...broadcast.split("/")].map(encodeURIComponent).join("/");
	const fragment = token === undefined ? "" : `#jwt=${encodeURIComponent(token)}`;
	const url = `${page.origin}/${path}?obs=1&relay=${encodeURIComponent(relayBase)}${fragment}`;
	return { url, width, height, reroute_audio: rerouteAudio, shutdown };
}

function parseEndpoint(value: string | URL, field: "relay" | "RTMP server"): URL {
	const raw = String(value);
	if (/[\s\\\u0085]/.test(raw)) throw new RangeError(`${field} URL must not contain whitespace or backslashes`);
	const url = URL.parse(raw);
	if (!url) throw new RangeError(`invalid ${field} URL: expected an absolute URL`);
	// Parsers drop empty userinfo, and special schemes also tolerate missing or extra slashes.
	if (url.hostname && !url.username && !url.password && /^[^:]+:\/*:?@/.test(raw))
		throw new RangeError(`${field} URL must not contain empty userinfo`);
	if (url.href.includes("#")) throw new RangeError(`${field} URL must not include a fragment`);
	return url;
}

function validateRelayUrl(relay: string | URL, token: string | undefined) {
	const url = parseEndpoint(relay, "relay");
	if (!RELAY_SCHEMES.includes(url.protocol)) throw new RangeError(`unsupported relay URL scheme: ${url.protocol}`);
	if (NETWORK_RELAY_SCHEMES.includes(url.protocol) && url.hostname === "") {
		throw new RangeError("relay URL must include a hostname");
	}
	if (["http:", "ws:", "tcp:"].includes(url.protocol) && (url.username !== "" || url.password !== "")) {
		throw new RangeError("cleartext relay URL must not contain userinfo");
	}
	if (token !== undefined) {
		if (token.length === 0 || token !== token.trim()) throw new RangeError("token must not be blank or padded");
		if (["http:", "ws:", "tcp:"].includes(url.protocol)) {
			throw new RangeError("Bearer token requires a secure relay URL");
		}
	}
	if ((url.protocol === "tcp:" || url.protocol === "tls:") && url.port === "") {
		throw new RangeError(`${url.protocol.slice(0, -1)} relay URL must include a port`);
	}
	if (url.protocol === "unix:" && url.pathname === "") throw new RangeError("unix relay URL must include a path");

	if (
		hasJwt(url.searchParams) ||
		(url.protocol === "unix:" && url.searchParams.getAll("path").some(unixPathHasJwt))
	) {
		throw new RangeError("remove the jwt parameter from the relay URL and pass it as token instead");
	}
}

function hasJwt(params: URLSearchParams): boolean {
	// Check decoded keys, including encoded control characters stripped by URL parsers.
	for (const key of params.keys()) {
		if (key.replace(/[\t\r\n]/g, "").toLowerCase() === "jwt") return true;
	}
	return false;
}

function unixPathHasJwt(path: string): boolean {
	const query = path.slice(path.indexOf("?") + 1);
	return path.includes("?") && hasJwt(new URLSearchParams(query));
}

function validateBroadcast(broadcast: string) {
	if (/\s/.test(broadcast)) throw new RangeError("invalid MoQ broadcast path: whitespace is not allowed");
	if (broadcast !== "" && broadcast.split("/").includes("")) {
		throw new RangeError("invalid MoQ broadcast path: empty path segments are not allowed");
	}
}

function validateRtmpServer(server: string | URL) {
	const url = parseEndpoint(server, "RTMP server");
	if (url.protocol !== "rtmp:" && url.protocol !== "rtmps:") {
		throw new RangeError("RTMP server URL must use rtmp: or rtmps:");
	}
	if (url.hostname === "") throw new RangeError("RTMP server URL must include a hostname");
	if (url.protocol === "rtmp:" && (url.username || url.password))
		throw new RangeError("cleartext RTMP server URL must not contain userinfo");
	if (url.pathname.includes("//")) throw new RangeError("RTMP server URL must not contain empty path segments");
}

function validateWhipUrl(value: string | URL, token: string | undefined) {
	if (typeof value === "string" && /[\s\\]/.test(value))
		throw new RangeError("WHIP URL must not contain whitespace or backslashes");
	let url: URL;
	try {
		url = new URL(value);
	} catch {
		throw new RangeError("invalid WHIP URL: expected an absolute URL");
	}
	const loopback = url.protocol === "http:" && ["localhost", "127.0.0.1", "[::1]"].includes(url.hostname);
	if (url.protocol !== "https:" && !loopback) throw new RangeError("WHIP URL must use HTTPS or loopback HTTP");
	if (url.username || url.password || (typeof value === "string" && /^[a-z][a-z\d+.-]*:\/\/[^/?#]*@/i.test(value)))
		throw new RangeError("WHIP URL must not contain credentials");
	if (url.href.includes("#")) throw new RangeError("WHIP URL must not contain a fragment");
	if (token !== undefined) {
		if (typeof token !== "string" || token.length === 0 || token.trim() !== token)
			throw new RangeError("token must not be blank or padded");
		if (url.protocol !== "https:") throw new RangeError("Bearer token requires a secure WHIP URL");
	}
}

// obs-websocket's bounds on each side of a canvas or output size.
const MIN_SIDE = 8;
const MAX_SIDE = 4096;

function fits(side: number): boolean {
	return Number.isInteger(side) && side >= MIN_SIDE && side <= MAX_SIDE;
}

// The whole kbps OBS stores for a bitrate in bits per second. The floor is what catches a caller
// passing kbps (`6000`, `128`), which would otherwise stream at a thousandth of the rate.
function kbps(bps: number | undefined, min: number): number | undefined {
	if (bps === undefined) return undefined;
	if (!Number.isFinite(bps) || bps < min) {
		throw new RangeError(`invalid bitrate: ${bps}, must be bits per second, at least ${min}`);
	}
	return Math.round(bps / 1000);
}

function majorMinor(version: string) {
	const [major, minor] = version.split(".", 2);
	return [Number.parseInt(major, 10) || 0, Number.parseInt(minor, 10) || 0];
}

const OUTPUT_NAMES: Record<string, string> = {
	virtualcam_output: "Virtual Camera",
	replay_buffer: "Replay Buffer",
	simple_stream: "Stream",
	adv_stream: "Stream",
	simple_file_output: "Recording",
	adv_file_output: "Recording",
};

function outputName(name: string): string {
	return Object.hasOwn(OUTPUT_NAMES, name) ? `${OUTPUT_NAMES[name]} (${name})` : name;
}

// The low-latency settings a Simple output encoder keeps. The MoQ service applies the keyframe
// cap to every encoder, tunes the supported families, and leaves unknown vendor settings alone.
// WHIP's service only applies B-frame and header settings. Non-x264 encoders keep the
// keyframe interval and lookahead because the profile's x264Settings do not reach them.
function ignored(destination: Destination["kind"], encoder: string): Ignored[] {
	if (encoder.startsWith("x264")) return [];
	if (destination === "whip") {
		return ["keyint", "lookahead"];
	}
	if (destination === "moq") {
		if (["nvenc", "qsv", "amd"].some((prefix) => encoder.startsWith(prefix))) return [];
		if (encoder.startsWith("apple")) return ["lookahead"];
		return ["bframes", "lookahead"];
	}
	return ["bframes", "keyint", "lookahead"];
}
