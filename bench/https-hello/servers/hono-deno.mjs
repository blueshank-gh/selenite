import { Hono } from "npm:hono@5.0.4";

const app = new Hono();
const port = Number(Deno.env.get("PORT") || 3443);
const cert = Deno.readTextFileSync(Deno.env.get("TLS_CERT"));
const key = Deno.readTextFileSync(Deno.env.get("TLS_KEY"));
let i = 0;

app.get("/", (c) => c.html("Hello World! (request number: " + i++ + ")"));

Deno.serve({
    hostname: "127.0.0.1",
    port,
    cert,
    key,
}, app.fetch);
console.log(`listening hono-deno port=${port}`);
