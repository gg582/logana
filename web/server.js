const http = require("node:http");
const net = require("node:net");
const next = require("next");

const dev = false;
const hostname = process.env.HOST || "0.0.0.0";
const port = Number(process.env.PORT || 23345);
const enginePort = Number(process.env.LOGANA_ENGINE_PORT || 24445);
const engineHost = process.env.LOGANA_ENGINE_HOST || "127.0.0.1";

const app = next({ dev, hostname, port });
const handle = app.getRequestHandler();

function buildUpgradeRequest(req, targetHost, targetPort) {
  const lines = [`${req.method} ${req.url} HTTP/${req.httpVersion}`];
  for (let i = 0; i < req.rawHeaders.length; i += 2) {
    const key = req.rawHeaders[i];
    const value = req.rawHeaders[i + 1];
    if (key.toLowerCase() === "host") {
      lines.push(`Host: ${targetHost}:${targetPort}`);
    } else {
      lines.push(`${key}: ${value}`);
    }
  }
  return `${lines.join("\r\n")}\r\n\r\n`;
}

app.prepare().then(() => {
  const server = http.createServer((req, res) => handle(req, res));

  server.on("upgrade", (req, socket, head) => {
    const urlPath = (req.url || "").split("?")[0];
    if (urlPath !== "/ws/stream") {
      socket.end(
        "HTTP/1.1 426 Upgrade Required\r\n" +
        "Connection: close\r\n" +
        "Content-Type: application/json\r\n" +
        "\r\n" +
        "{\"error\":\"Only /ws/stream upgrade is supported\"}"
      );
      return;
    }

    const upstream = net.connect(enginePort, engineHost, () => {
      upstream.write(buildUpgradeRequest(req, engineHost, enginePort));
      if (head && head.length > 0) upstream.write(head);
      socket.pipe(upstream);
      upstream.pipe(socket);
    });

    const closeBoth = () => {
      if (!socket.destroyed) socket.destroy();
      if (!upstream.destroyed) upstream.destroy();
    };

    upstream.on("error", () => {
      if (!socket.destroyed) {
        socket.end(
          "HTTP/1.1 502 Bad Gateway\r\n" +
          "Connection: close\r\n" +
          "Content-Type: application/json\r\n" +
          "\r\n" +
          "{\"error\":\"engine ws upstream unavailable\"}"
        );
      }
    });
    socket.on("error", closeBoth);
    socket.on("close", () => { if (!upstream.destroyed) upstream.destroy(); });
    upstream.on("close", () => { if (!socket.destroyed) socket.destroy(); });
  });

  server.listen(port, hostname);
}).catch((error) => {
  console.error("failed to start HTTP/1.1 server", error);
  process.exit(1);
});
