/** Read the demo source's 32 luminance cells, ignoring video without its sync byte. */
export function captureDelay(cells: Uint8Array | Uint8ClampedArray, stride: number) {
	let bits = 0;
	for (let i = 0; i < 32; i++) if (cells[i * stride] > 128) bits |= 1 << i;
	if ((bits & 255) !== 0xa5) return;
	const ms = (Date.now() - (bits >>> 8)) & 0xffffff;
	return ms < 60000 ? ms : undefined;
}
