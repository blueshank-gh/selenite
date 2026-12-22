import fs from "node:fs";
import https from "node:https";

const port = Number(process.env.PORT || 3443);
const cert = fs.readFileSync(process.env.TLS_CERT);
const key = fs.readFileSync(process.env.TLS_KEY);
let i = 0;

const server = https.createServer({ cert, key }, (req, res) => {
    const body = "Hello World! (request number: " + i++ + ")";
    res.writeHead(200, {
        "content-type": "text/html; charset=utf-8",
        "content-length": Buffer.byteLength(body),
    });
    res.end(body);
});
server.listen(port, "127.0.0.1", () => {
    console.log(`listening native-node port=${server.address().port}`);
});
