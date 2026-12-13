# OBS Browser Source spike

An unpublished, experimental page that plays a [Media over QUIC](https://moq.dev/) broadcast inside an
OBS Studio Browser Source with [`@moq/watch`](https://www.npmjs.com/package/@moq/watch), so a stock OBS
needs no plugin. It exists to measure OBS's embedded Chromium (CEF) against the native MoQ Source; see
[the benchmark](../docs/browser-source-cef-benchmark.md). It is not part of the published `@moq/obs` package
and keeps its own lockfile, outside the root workspace.

```sh
cd browser-source
bun install
bun run serve   # http://127.0.0.1:8089/
```

Add a Browser Source with this URL:

```text
http://127.0.0.1:8089/?url=https://cdn.moq.dev/demo&broadcast=bbb.hang
```

| Parameter | Meaning |
| --- | --- |
| `url` | Relay URL (`https:`, or `http:` for a local relay). Required. |
| `broadcast` | Broadcast path under `url`. Defaults to the URL's own path. |
| `#token=` | Bearer token, in the fragment so it never reaches the page's server; requires an `https:` relay. `?token=` also works. |
| `muted` | `1` starts muted. |
| `debug` | `1` shows transport, codec, frame rate, delay, and the browser's WebTransport, GPU, and WebCodecs support, and logs a JSON sample each second. |
| `layer-name`, `layer-width`, `layer-height` | Read by OBS when the link is dragged onto a scene: the new source's name and size. |

The page is transparent until video arrives and shows an error only when the operator must fix
something (a bad URL, a refused token, or a broadcast that needs a newer player).
`/clock` serves the millisecond wall clock the benchmark reads latency against.
