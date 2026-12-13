// Encode the low 24 bits of Unix milliseconds in the top row, after a sync byte.
// All boxes read the same capture time. Restore the original 30 fps media clock afterward.
const filters = ["settb=1/1000", "setpts=time(0)*1000", "drawbox=0:0:iw:24:black:fill"];
for (let i = 0; i < 32; i++) {
	const bit = i < 8 ? String((0xa5 >> i) & 1) : `bitand(round(t*1000),${2 ** (i - 8)})`;
	filters.push(`drawbox=${20 * i}:0:20:24:white:fill:enable='${bit}'`);
}
filters.push("setpts=N/30/TB");
/** Start a single clock-stamped publisher, optionally reporting progress for the smoke check. */
export function publish(progress = false) {
	return Bun.spawn(
		[
			"ffmpeg",
			"-hide_banner",
			"-loglevel",
			"warning",
			...(progress ? ["-progress", "pipe:1"] : []),
			"-re",
			"-f",
			"lavfi",
			"-i",
			"testsrc2=size=640x360:rate=30",
			"-f",
			"lavfi",
			"-i",
			"sine=frequency=440",
			"-vf",
			filters.join(","),
			...(progress ? ["-t", "60"] : []),
			"-c:v",
			"libx264",
			"-preset",
			"ultrafast",
			"-tune",
			"zerolatency",
			"-g",
			"30",
			"-c:a",
			"aac",
			"-flvflags",
			"no_duration_filesize",
			"-f",
			"flv",
			"rtmp://127.0.0.1:1935/live/demo",
		],
		{ stderr: "inherit", stdout: "pipe" },
	);
}
if (import.meta.main) {
	const encoder = publish();
	process.on("exit", () => encoder.kill());
	process.exit(await encoder.exited);
}
