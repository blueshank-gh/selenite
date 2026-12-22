import { Hono } from "hono";
import fs from "node:fs";

const app = new Hono();
const port = Number(process.env.PORT || 3443);
const cert = fs.readFileSync(process.env.TLS_CERT);
const key = fs.readFileSync(process.env.TLS_KEY);
let i = 0;

app.get("/", (c) => c.html("Hello World! (request number: " + i++ + ")"));

const server = Bun.serve({
    hostname: "127.0.0.1",
    port,
    tls: { cert, key },
    fetch: app.fetch,
});
console.log(`listening hono-bun port=${server.port}`);
