#!/usr/bin/env node
import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));

function parseArgs(argv) {
  let port = Number(process.env.PORT || 15175);
  let host = process.env.HOST || '127.0.0.1';
  let threeDir = process.env.THREE_DIR || '';
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--port' && argv[i + 1]) {
      port = Number(argv[++i]);
    } else if (a === '--host' && argv[i + 1]) {
      host = argv[++i];
    } else if (a === '--three-dir' && argv[i + 1]) {
      threeDir = argv[++i];
    }
  }
  return { port, host, threeDir };
}

function resolveThreeDir(explicitDir) {
  const candidates = [
    explicitDir,
    path.join(__dirname, 'node_modules', 'three'),
    path.resolve(__dirname, '..', '..', '..', '..', 'hudsons-game', 'node_modules', 'three'),
    '/home/kernel_sanders/dev/hudsons-game/node_modules/three',
  ].filter(Boolean);

  for (const dir of candidates) {
    const resolved = path.resolve(dir);
    if (fs.existsSync(path.join(resolved, 'build', 'three.webgpu.js'))) {
      return resolved;
    }
  }
  throw new Error(
    `Could not locate Three.js WebGPU build (build/three.webgpu.js). ` +
    `Set THREE_DIR=/path/to/node_modules/three or install three in ${path.join(__dirname, 'node_modules')}.`
  );
}

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.png': 'image/png',
  '.svg': 'image/svg+xml',
  '.wasm': 'application/wasm',
};

function safeJoin(root, relPath) {
  const cleaned = path.posix.normalize('/' + relPath).replace(/^\/+/, '');
  const full = path.resolve(root, cleaned);
  if (full !== root && !full.startsWith(root + path.sep)) {
    return null;
  }
  return full;
}

const { port, host, threeDir: argThreeDir } = parseArgs(process.argv.slice(2));
const threeRoot = resolveThreeDir(argThreeDir);

const server = http.createServer((req, res) => {
  const url = new URL(req.url || '/', `http://${host}:${port}`);
  const pathname = decodeURIComponent(url.pathname);

  let filePath = null;
  if (pathname.startsWith('/vendor/three/')) {
    filePath = safeJoin(threeRoot, pathname.slice('/vendor/three/'.length));
  } else if (pathname === '/' || pathname === '/index.html') {
    filePath = path.join(__dirname, 'index.html');
  } else {
    filePath = safeJoin(__dirname, pathname);
  }

  if (!filePath || !fs.existsSync(filePath) || fs.statSync(filePath).isDirectory()) {
    res.writeHead(404, { 'Content-Type': 'text/plain; charset=utf-8' });
    res.end(`Not found: ${pathname}`);
    return;
  }

  const ext = path.extname(filePath).toLowerCase();
  res.writeHead(200, {
    'Content-Type': MIME[ext] || 'application/octet-stream',
    'Cache-Control': 'no-store',
  });
  fs.createReadStream(filePath).pipe(res);
});

server.listen(port, host, () => {
  console.log(`twin-03-instances Three.js WebGPU server: http://${host}:${port}/ (three: ${threeRoot})`);
});
