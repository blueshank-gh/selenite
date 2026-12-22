const port = Number(Deno.env.get("PORT") || 3443);
const cert = Deno.readTextFileSync(Deno.env.get("TLS_CERT"));
const key = Deno.readTextFileSync(Deno.env.get("TLS_KEY"));
let i = 0;

Deno.serve({
    hostname: "127.0.0.1",
    port,
    cert,
    key,
}, () => new Response("Hello World! (request number: " + i++ + ")", {
    headers: { "content-type": "text/html; charset=utf-8" },
}));
console.log(`listening native-deno port=${port}`);
