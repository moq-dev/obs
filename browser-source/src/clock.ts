// The local wall clock to the millisecond, in the format the benchmark publisher burns into frames,
// so one OBS screenshot holding both reads glass-to-glass latency as their difference.
const clock = document.querySelector("#clock");
if (!clock) throw new Error("clock.html is missing #clock");

const pad = (value: number, width = 2) => String(value).padStart(width, "0");
const tick = () => {
	const now = new Date();
	clock.textContent = `${pad(now.getHours())}:${pad(now.getMinutes())}:${pad(now.getSeconds())}.${pad(now.getMilliseconds(), 3)}`;
	requestAnimationFrame(tick);
};
tick();
