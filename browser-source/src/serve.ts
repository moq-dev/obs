// Serve the production bundle on loopback, a secure context, so OBS can load it as a Browser Source.
import clock from "./clock.html";
import page from "./index.html";

const port = Number(process.env.PORT ?? 8089);
const server = Bun.serve({ hostname: "127.0.0.1", port, development: false, routes: { "/": page, "/clock": clock } });
console.log(`Browser Source page: ${server.url}?url=<relay>&broadcast=<path>&debug=1`);
console.log(`Wall clock page: ${server.url}clock`);
