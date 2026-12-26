import fs from 'node:fs';
import path from 'node:path';
import type { IncomingMessage, ServerResponse } from 'node:http';
import { defineConfig, type Plugin } from 'vite';
import react from '@vitejs/plugin-react';
import type { RecentMatch } from './src/model/types';

const REPO_ROOT = path.resolve(__dirname, '..');
const PLANS_DIR = path.join(REPO_ROOT, 'plans');
const CONTRACT_DIR = path.join(REPO_ROOT, 'contract');
const CONFIG_PATH = path.join(__dirname, '.sc-ai-editor.json');

function safePlanName(raw: string): string | null {
  const clean = raw.replace(/\.json$/i, '').trim();
  if (!clean || !/^[a-zA-Z0-9_-]+$/.test(clean)) return null;
  return clean;
}

function atomicWriteJson(targetPath: string, data: unknown): void {
  fs.mkdirSync(path.dirname(targetPath), { recursive: true });
  const tmpPath = `${targetPath}.${process.pid}.${Date.now()}.tmp`;
  const payload = JSON.stringify(data, null, 2) + '\n';
  fs.writeFileSync(tmpPath, payload, 'utf8');
  fs.renameSync(tmpPath, targetPath);
}

function readJsonBody(req: IncomingMessage): Promise<unknown> {
  return new Promise((resolve, reject) => {
    const chunks: Buffer[] = [];
    req.on('data', (c: Buffer) => chunks.push(c));
    req.on('end', () => {
      try {
        const text = Buffer.concat(chunks).toString('utf8');
        resolve(text ? JSON.parse(text) : {});
      } catch (e) {
        reject(e);
      }
    });
    req.on('error', reject);
  });
}

function sendJson(res: ServerResponse, status: number, body: unknown): void {
  res.statusCode = status;
  res.setHeader('Content-Type', 'application/json; charset=utf-8');
  res.end(JSON.stringify(body));
}

function readEditorConfig(): { clientDir: string } {
  try {
    if (fs.existsSync(CONFIG_PATH)) {
      const parsed = JSON.parse(fs.readFileSync(CONFIG_PATH, 'utf8'));
      if (typeof parsed?.clientDir === 'string') return { clientDir: parsed.clientDir };
    }
  } catch {
    // ignore broken config
  }
  // Fallback: read clientDir from WPF configurator config if present.
  const wpfConfigCandidates = [
    path.join(REPO_ROOT, 'configurator', 'bin', 'Release', 'net11.0-windows', 'config.json'),
    path.join(REPO_ROOT, 'configurator', 'bin', 'Debug', 'net11.0-windows', 'config.json'),
    path.join(REPO_ROOT, 'configurator', 'config.json'),
  ];
  for (const p of wpfConfigCandidates) {
    try {
      if (fs.existsSync(p)) {
        const parsed = JSON.parse(fs.readFileSync(p, 'utf8'));
        if (typeof parsed?.clientDir === 'string' && parsed.clientDir.trim()) {
          return { clientDir: parsed.clientDir.trim() };
        }
      }
    } catch {
      // ignore
    }
  }
  return { clientDir: '' };
}

// Reuse the telemetry poll. Only re-read the bounded tail after a match is appended.
let recentCache: { key: string; matches: RecentMatch[] } | undefined;

function recentMatches(writeDir: string): RecentMatch[] | null {
  const file = path.join(writeDir, 'match-history.jsonl');
  try {
    const stat = fs.statSync(file, { throwIfNoEntry: false });
    if (!stat) return [];
    const key = `${file}:${stat.size}:${stat.mtimeMs}`;
    if (key === recentCache?.key) return recentCache.matches;
    const tail = Buffer.alloc(Math.min(stat.size, 32 * 1024));
    const fd = fs.openSync(file, 'r');
    let bytes: number;
    try {
      bytes = fs.readSync(fd, tail, 0, tail.length, stat.size - tail.length);
    } finally {
      fs.closeSync(fd);
    }
    const matches: RecentMatch[] = [];
    for (const line of tail.toString('utf8', 0, bytes).split(/\r?\n/).reverse()) {
      if (!line) continue;
      try {
        const r = JSON.parse(line);
        if (typeof r?.winner !== 'boolean' || typeof r.timestamp !== 'string') continue;
        matches.push({
          timestamp: r.timestamp,
          winner: r.winner,
          map: typeof r.map === 'string' ? r.map : '',
          matchup: r.myTeam && r.enemyTeam ? `${r.myTeam} vs ${r.enemyTeam}` : '',
        });
        if (matches.length === 5) break;
      } catch {
        // A truncated first line or an in-progress write is not a result.
      }
    }
    recentCache = { key, matches };
    return matches;
  } catch {
    return null;
  }
}

function scAiLocalApiPlugin(): Plugin {
  return {
    name: 'sc-ai-local-api',
    configureServer(server) {
      server.middlewares.use(async (req, res, next) => {
        const url = (req.url || '').split('?')[0];
        if (!url.startsWith('/api/')) return next();

        try {
          // GET /api/plans -> list all plans in repo plans/
          if (req.method === 'GET' && url === '/api/plans') {
            fs.mkdirSync(PLANS_DIR, { recursive: true });
            const files = fs.readdirSync(PLANS_DIR).filter((f) => f.endsWith('.json'));
            const items = files.map((file) => {
              const name = file.replace(/\.json$/i, '');
              let title = name;
              let race = '';
              try {
                const parsed = JSON.parse(fs.readFileSync(path.join(PLANS_DIR, file), 'utf8'));
                if (typeof parsed?.meta?.title === 'string') title = parsed.meta.title;
                if (typeof parsed?.meta?.race === 'string') race = parsed.meta.race;
              } catch {
                // keep defaults
              }
              return { name, file, title, race };
            });
            return sendJson(res, 200, { plans: items });
          }

          // GET /api/plans/:name
          if (req.method === 'GET' && url.startsWith('/api/plans/')) {
            const name = safePlanName(decodeURIComponent(url.slice('/api/plans/'.length)));
            if (!name) return sendJson(res, 400, { error: '无效的方案文件名（仅允许字母/数字/_/-）' });
            const filePath = path.join(PLANS_DIR, `${name}.json`);
            if (!fs.existsSync(filePath)) return sendJson(res, 404, { error: `找不到方案：${name}.json` });
            const data = JSON.parse(fs.readFileSync(filePath, 'utf8'));
            return sendJson(res, 200, { name, plan: data });
          }

          // POST /api/plans/:name -> atomic save to repo plans/<name>.json
          if (req.method === 'POST' && url.startsWith('/api/plans/')) {
            const name = safePlanName(decodeURIComponent(url.slice('/api/plans/'.length)));
            if (!name) return sendJson(res, 400, { error: '无效的方案文件名（仅允许字母/数字/_/-）' });
            const body = (await readJsonBody(req)) as { plan?: unknown };
            if (!body?.plan || typeof body.plan !== 'object') {
              return sendJson(res, 400, { error: '缺少 plan 对象' });
            }
            const target = path.join(PLANS_DIR, `${name}.json`);
            atomicWriteJson(target, body.plan);
            return sendJson(res, 200, { ok: true, path: target });
          }

          // GET /api/config
          if (req.method === 'GET' && url === '/api/config') {
            return sendJson(res, 200, readEditorConfig());
          }

          // POST /api/config
          if (req.method === 'POST' && url === '/api/config') {
            const body = (await readJsonBody(req)) as { clientDir?: string };
            const clientDir = typeof body?.clientDir === 'string' ? body.clientDir.trim() : '';
            atomicWriteJson(CONFIG_PATH, { clientDir });
            return sendJson(res, 200, { ok: true, clientDir });
          }

          // POST /api/deploy -> atomic write directly into <clientDir>/bwapi-data/AI/plans/<name>.json
          if (req.method === 'POST' && url === '/api/deploy') {
            const body = (await readJsonBody(req)) as { clientDir?: string; name?: string; plan?: unknown };
            const clientDir = (body?.clientDir || readEditorConfig().clientDir || '').trim();
            if (!clientDir) return sendJson(res, 400, { error: '请先填写 StarCraft 客户端目录' });
            const bwapiData = path.join(clientDir, 'bwapi-data');
            if (!fs.existsSync(bwapiData)) {
              return sendJson(res, 400, { error: `目录下未找到 bwapi-data：${clientDir}` });
            }
            const name = safePlanName(body?.name || '');
            if (!name) return sendJson(res, 400, { error: '无效的方案名（仅允许字母/数字/_/-）' });
            if (!body?.plan || typeof body.plan !== 'object') {
              return sendJson(res, 400, { error: '缺少 plan 对象' });
            }
            const target = path.join(bwapiData, 'AI', 'plans', `${name}.json`);
            atomicWriteJson(target, body.plan);
            return sendJson(res, 200, { ok: true, path: target });
          }

          // GET /api/telemetry -> live snapshot from bwapi-data/write/state.json
          if (req.method === 'GET' && url === '/api/telemetry') {
            const { clientDir } = readEditorConfig();
            if (!clientDir) return sendJson(res, 200, { available: false });
            const writeDir = path.join(clientDir, 'bwapi-data', 'write');
            const statePath = path.join(writeDir, 'state.json');
            const errPath = path.join(writeDir, 'plan-errors.log');
            let state: unknown = null;
            let errorsTail: string[] = [];
            if (fs.existsSync(statePath)) {
              try {
                state = JSON.parse(fs.readFileSync(statePath, 'utf8'));
              } catch {
                state = null;
              }
            }
            if (fs.existsSync(errPath)) {
              try {
                errorsTail = fs
                  .readFileSync(errPath, 'utf8')
                  .split(/\r?\n/)
                  .filter(Boolean)
                  .slice(-8);
              } catch {
                errorsTail = [];
              }
            }
            return sendJson(res, 200, {
              available: Boolean(state), state, errorsTail, clientDir, recentMatches: recentMatches(writeDir),
            });
          }

          return sendJson(res, 404, { error: 'Unknown API endpoint' });
        } catch (err) {
          const message = err instanceof Error ? err.message : String(err);
          return sendJson(res, 500, { error: message });
        }
      });
    },
  };
}

export default defineConfig({
  plugins: [react(), scAiLocalApiPlugin()],
  resolve: {
    alias: {
      '@contract': CONTRACT_DIR,
      '@plans': PLANS_DIR,
    },
  },
  server: {
    port: 5173,
    fs: {
      allow: [REPO_ROOT],
    },
  },
});
