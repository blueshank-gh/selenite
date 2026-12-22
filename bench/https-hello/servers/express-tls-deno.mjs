import express from "npm:express@5.3.0";
import fs from "node:fs";
import https from "node:https";

const app = express();
const port = Number(process.env.PORT || 3443);
const cert = fs.readFileSync(process.env.TLS_CERT);
const key = fs.readFileSync(process.env.TLS_KEY);
let i = 0;

app.get("/", (req, res) => {
    res.send("Hello World! (request number: " + i++ + ")");
});

const server = https.createServer({ cert, key }, app);
server.listen(port, "127.0.0.1", () => {
    console.log(`listening express port=${server.address().port}`);
});
