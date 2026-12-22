import tls from "node:tls";

const port = Number(process.argv[2]);

const socket = tls.connect({
    host: "127.0.0.1",
    port,
    rejectUnauthorized: false,
    ALPNProtocols: ["http/1.1"],
    minVersion: "TLSv1.3",
    maxVersion: "TLSv1.3",
}, () => {
    socket.write("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nAccept-Encoding: identity\r\n\r\n");
});

let data = "";
const timer = setTimeout(() => {
    console.error("timeout");
    process.exit(2);
}, 5000);

socket.on("data", (chunk) => {
    data += chunk.toString("utf8");
});
socket.on("error", (error) => {
    console.error(error.message);
    process.exit(1);
});
socket.on("end", () => {
    clearTimeout(timer);
    const split = data.indexOf("\r\n\r\n");
    if (split === -1) {
        console.error("invalid response");
        process.exit(1);
    }
    const head = data.slice(0, split).split("\r\n");
    const status = Number(head[0].split(" ")[1]);
    const headers = {};
    for (const line of head.slice(1)) {
        const colon = line.indexOf(":");
        if (colon > 0) {
            headers[line.slice(0, colon).trim().toLowerCase()] = line.slice(colon + 1).trim();
        }
    }
    const rawBody = data.slice(split + 4);
    let body = rawBody;
    if ((headers["transfer-encoding"] || "").toLowerCase().includes("chunked")) {
        body = "";
        let pos = 0;
        while (pos < rawBody.length) {
            const lineEnd = rawBody.indexOf("\r\n", pos);
            if (lineEnd === -1) {
                break;
            }
            const size = parseInt(rawBody.slice(pos, lineEnd), 16);
            if (!Number.isFinite(size) || size === 0) {
                break;
            }
            body += rawBody.slice(lineEnd + 2, lineEnd + 2 + size);
            pos = lineEnd + 2 + size + 2;
        }
    }
    console.log(JSON.stringify({
        tls: socket.getProtocol(),
        alpn: socket.alpnProtocol,
        status,
        contentType: headers["content-type"] || null,
        body,
    }));
});
