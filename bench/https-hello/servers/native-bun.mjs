import fs from "node:fs";

const port = Number(process.env.PORT || 3443);
const cert = fs.readFileSync(process.env.TLS_CERT);
const key = fs.readFileSync(process.env.TLS_KEY);
let i = 0;

const server = Bun.serve({
    hostname: "127.0.0.1",
    port,
    tls: { cert, key },
    fetch() {
        return new Response("Hello World! (request number: " + i++ + ")", {
            headers: { "content-type": "text/html; charset=utf-8" },
        });
    },
});
console.log(`listening native-bun port=${server.port}`);
