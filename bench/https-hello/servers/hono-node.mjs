import { serve } from "@hono/node-server";
import { Hono } from "hono";
import fs from "node:fs";
import https from "node:https";

const app = new Hono();
const port = Number(process.env.PORT || 3443);
const cert = fs.readFileSync(process.env.TLS_CERT);
const key = fs.readFileSync(process.env.TLS_KEY);
let i = 0;

app.get("/", (c) => c.html("Hello World! (request number: " + i++ + ")"));

serve({
    fetch: app.fetch,
    hostname: "127.0.0.1",
    port,
    createServer: https.createServer,
    serverOptions: { cert, key },
}, (info) => {
    console.log(`listening hono-node port=${info.port}`);
});
