import type { RealtimeSnapshot, StatsResponse, UsageLog } from './types';

export interface ConnectionConfig {
  baseUrl: string;
  adminToken: string;
  demoMode: boolean;
}

const STORAGE_KEY = 'cpp_proxy_dashboard_conn_v1';

export function defaultBaseUrl(): string {
  if (typeof window !== 'undefined' && window.location.pathname.startsWith('/ui')) {
    return window.location.origin;
  }
  return 'http://127.0.0.1:8080';
}

export function loadConnectionConfig(): ConnectionConfig {
  try {
    const raw = localStorage.getItem(STORAGE_KEY);
    if (raw) {
      const parsed = JSON.parse(raw) as Partial<ConnectionConfig>;
      return {
        baseUrl: typeof parsed.baseUrl === 'string' && parsed.baseUrl ? parsed.baseUrl : defaultBaseUrl(),
        adminToken: typeof parsed.adminToken === 'string' ? parsed.adminToken : '',
        demoMode: Boolean(parsed.demoMode),
      };
    }
  } catch {
    // ignore corrupted storage
  }
  return {
    baseUrl: defaultBaseUrl(),
    adminToken: '',
    demoMode: false,
  };
}

export function saveConnectionConfig(cfg: ConnectionConfig): void {
  localStorage.setItem(STORAGE_KEY, JSON.stringify(cfg));
}

function normalizeBase(url: string): string {
  return url.trim().replace(/\/+$/, '');
}

export class ApiError extends Error {
  status: number;
  constructor(status: number, message: string) {
    super(message);
    this.status = status;
  }
}

async function requestJson<T>(
  cfg: ConnectionConfig,
  path: string,
  init: RequestInit = {},
): Promise<T> {
  const headers = new Headers(init.headers);
  if (cfg.adminToken) {
    headers.set('Authorization', `Bearer ${cfg.adminToken}`);
  }
  if (init.body && !headers.has('Content-Type')) {
    headers.set('Content-Type', 'application/json');
  }
  const resp = await fetch(`${normalizeBase(cfg.baseUrl)}${path}`, {
    ...init,
    headers,
  });
  const text = await resp.text();
  let data: unknown = null;
  try {
    data = text ? JSON.parse(text) : null;
  } catch {
    data = null;
  }
  if (!resp.ok) {
    let msg = `HTTP ${resp.status}`;
    if (data && typeof data === 'object' && 'error' in data) {
      const errObj = (data as { error?: { message?: unknown } }).error;
      if (typeof errObj?.message === 'string' && errObj.message) {
        msg = errObj.message;
      }
    }
    throw new ApiError(resp.status, msg);
  }
  return data as T;
}

export async function fetchRealtime(cfg: ConnectionConfig): Promise<RealtimeSnapshot> {
  return requestJson<RealtimeSnapshot>(cfg, '/admin/realtime');
}

export async function fetchStats(cfg: ConnectionConfig, since = 0): Promise<StatsResponse> {
  const qs = since > 0 ? `?since=${since}` : '';
  return requestJson<StatsResponse>(cfg, `/admin/stats${qs}`);
}

export async function fetchLogs(
  cfg: ConnectionConfig,
  params: { limit: number; offset: number; userId?: string; keyId?: string },
): Promise<{ logs: UsageLog[]; storage_enabled?: boolean }> {
  const sp = new URLSearchParams();
  sp.set('limit', String(params.limit));
  sp.set('offset', String(params.offset));
  if (params.userId) sp.set('user_id', params.userId);
  if (params.keyId) sp.set('key_id', params.keyId);
  return requestJson<{ logs: UsageLog[]; storage_enabled?: boolean }>(
    cfg,
    `/admin/logs?${sp.toString()}`,
  );
}

export async function createKey(
  cfg: ConnectionConfig,
  payload: {
    id?: string;
    name: string;
    base_url: string;
    api_key: string;
    weight: number;
    max_concurrency: number;
    enabled: boolean;
  },
) {
  return requestJson(cfg, '/admin/keys', {
    method: 'POST',
    body: JSON.stringify(payload),
  });
}

export async function patchKey(
  cfg: ConnectionConfig,
  id: string,
  payload: Record<string, unknown>,
) {
  return requestJson(cfg, `/admin/keys/${encodeURIComponent(id)}`, {
    method: 'PATCH',
    body: JSON.stringify(payload),
  });
}

export async function deleteKey(cfg: ConnectionConfig, id: string) {
  return requestJson(cfg, `/admin/keys/${encodeURIComponent(id)}`, {
    method: 'DELETE',
  });
}

export async function createUser(
  cfg: ConnectionConfig,
  payload: {
    id?: string;
    name: string;
    max_concurrency: number;
    rpm_limit: number;
    token_quota: number;
    allowed_models: string[];
    enabled: boolean;
  },
): Promise<{ id: string; name: string; api_key: string; key_prefix: string }> {
  return requestJson(cfg, '/admin/users', {
    method: 'POST',
    body: JSON.stringify(payload),
  });
}

export async function patchUser(
  cfg: ConnectionConfig,
  id: string,
  payload: Record<string, unknown>,
): Promise<{ id: string; api_key?: string }> {
  return requestJson(cfg, `/admin/users/${encodeURIComponent(id)}`, {
    method: 'PATCH',
    body: JSON.stringify(payload),
  });
}

export async function deleteUser(cfg: ConnectionConfig, id: string) {
  return requestJson(cfg, `/admin/users/${encodeURIComponent(id)}`, {
    method: 'DELETE',
  });
}

// Local mock data generator for Demo Mode preview before connecting to a live server.
let demoTick = 0;

export function generateDemoData(): {
  realtime: RealtimeSnapshot;
  stats: StatsResponse;
  logs: UsageLog[];
} {
  demoTick += 1;
  const now = Date.now();
  const nowSec = Math.floor(now / 1000);
  const wave = Math.round(14 + Math.sin(demoTick * 0.45) * 9 + (demoTick % 5));
  const activeConns = wave + 6 + (demoTick % 4);
  const totalReq = 1480 + demoTick * 3;
  const promptTok = 2_840_000 + demoTick * 4200;
  const cacheHit = Math.round(promptTok * 0.74);
  const compTok = 610_000 + demoTick * 1100;

  const realtime: RealtimeSnapshot = {
    ts_ms: now,
    storage_enabled: true,
    metrics: {
      connections_total: 4200 + demoTick * 4,
      active_connections: activeConns,
      header_timeouts_total: 3,
      deepseek_in_flight: wave,
      deepseek_retries_total: 18,
      auth_rejected_total: 7,
      rate_limited_total: 14,
      tokens: {
        prompt: promptTok,
        completion: compTok,
        cache_hit: cacheHit,
      },
      outcomes: {
        success: totalReq - 26,
        upstream_4xx: 12,
        upstream_5xx: 4,
        timeout: 2,
        gateway_error: 1,
        interrupted: 2,
        downstream_error: 5,
        upstream_other: 0,
      },
      duration: { count: totalReq, avg_ms: 2840.5 },
      ttft: {
        count: totalReq - 3,
        avg_ms: 412.8,
        buckets: [
          { le: '0.1', cumulative: 42, count: 42 },
          { le: '0.25', cumulative: 380, count: 338 },
          { le: '0.5', cumulative: 990, count: 610 },
          { le: '1', cumulative: 1320, count: 330 },
          { le: '2.5', cumulative: 1435, count: 115 },
          { le: '5', cumulative: 1465, count: 30 },
          { le: '10', cumulative: 1474, count: 9 },
          { le: '+Inf', cumulative: 1477, count: 3 },
        ],
      },
    },
    keys: [
      {
        id: 'ds-primary-1',
        name: 'DeepSeek 主力 Key A',
        base_url: 'https://api.deepseek.com/chat/completions',
        masked_key: 'sk-****9f2a',
        weight: 2,
        max_concurrency: 32,
        enabled: true,
        cooling_down: false,
        cooldown_remaining_ms: 0,
        in_flight: Math.max(1, Math.round(wave * 0.58)),
        total_requests: 890 + demoTick * 2,
        total_errors: 3,
        total_429s: 2,
        last_error: '',
      },
      {
        id: 'ds-primary-2',
        name: 'DeepSeek 主力 Key B',
        base_url: 'https://api.deepseek.com/chat/completions',
        masked_key: 'sk-****4c81',
        weight: 2,
        max_concurrency: 32,
        enabled: true,
        cooling_down: false,
        cooldown_remaining_ms: 0,
        in_flight: Math.max(0, wave - Math.round(wave * 0.58)),
        total_requests: 540 + demoTick,
        total_errors: 1,
        total_429s: 1,
        last_error: '',
      },
      {
        id: 'ds-backup-3',
        name: 'DeepSeek 备用 Key C',
        base_url: 'https://api.deepseek.com/chat/completions',
        masked_key: 'sk-****e07b',
        weight: 1,
        max_concurrency: 16,
        enabled: true,
        cooling_down: demoTick % 12 < 4,
        cooldown_remaining_ms: demoTick % 12 < 4 ? (4 - (demoTick % 12)) * 2000 : 0,
        in_flight: 0,
        total_requests: 50,
        total_errors: 4,
        total_429s: 4,
        last_error: 'upstream 429 rate limited',
      },
    ],
    users: [
      {
        id: 'alice',
        name: 'Alice (研发组)',
        key_prefix: 'sk-proxy-a8f31',
        enabled: true,
        max_concurrency: 16,
        rpm_limit: 120,
        token_quota: 5_000_000,
        tokens_used: 1_920_400 + demoTick * 1800,
        allowed_models: ['deepseek-chat', 'deepseek-reasoner'],
        in_flight: Math.round(wave * 0.5),
      },
      {
        id: 'bob',
        name: 'Bob (数据分析)',
        key_prefix: 'sk-proxy-9b1c2',
        enabled: true,
        max_concurrency: 12,
        rpm_limit: 60,
        token_quota: 2_000_000,
        tokens_used: 1_510_000 + demoTick * 900,
        allowed_models: ['deepseek-chat'],
        in_flight: Math.round(wave * 0.3),
      },
      {
        id: 'ci-bot',
        name: 'Code Review Bot',
        key_prefix: 'sk-proxy-77e04',
        enabled: true,
        max_concurrency: 8,
        rpm_limit: 180,
        token_quota: 0,
        tokens_used: 642_100 + demoTick * 500,
        allowed_models: [],
        in_flight: Math.max(0, wave - Math.round(wave * 0.8)),
      },
    ],
  };

  const stats: StatsResponse = {
    storage_enabled: true,
    totals: {
      requests: totalReq,
      prompt_tokens: promptTok,
      completion_tokens: compTok,
      cache_hit_tokens: cacheHit,
      cache_miss_tokens: promptTok - cacheHit,
      total_tokens: promptTok + compTok,
      avg_ttft_ms: 412.8,
      avg_duration_ms: 2840.5,
    },
    by_model: [
      {
        model: 'deepseek-chat',
        requests: Math.round(totalReq * 0.72),
        prompt_tokens: Math.round(promptTok * 0.68),
        completion_tokens: Math.round(compTok * 0.62),
        cache_hit_tokens: Math.round(cacheHit * 0.75),
        cache_miss_tokens: Math.round((promptTok - cacheHit) * 0.5),
        total_tokens: Math.round((promptTok + compTok) * 0.67),
        avg_ttft_ms: 342.1,
        avg_duration_ms: 1920.4,
      },
      {
        model: 'deepseek-reasoner',
        requests: Math.round(totalReq * 0.28),
        prompt_tokens: Math.round(promptTok * 0.32),
        completion_tokens: Math.round(compTok * 0.38),
        cache_hit_tokens: Math.round(cacheHit * 0.25),
        cache_miss_tokens: Math.round((promptTok - cacheHit) * 0.5),
        total_tokens: Math.round((promptTok + compTok) * 0.33),
        avg_ttft_ms: 615.3,
        avg_duration_ms: 5210.2,
      },
    ],
  };

  const models = ['deepseek-chat', 'deepseek-reasoner'];
  const users = ['alice', 'bob', 'ci-bot'];
  const keys = ['ds-primary-1', 'ds-primary-2', 'ds-backup-3'];
  const logs: UsageLog[] = Array.from({ length: 20 }, (_, i) => {
    const id = totalReq - i;
    const isErr = i === 7;
    const isReasoner = i % 3 === 0;
    const pt = 800 + ((id * 173) % 4200);
    const ch = Math.round(pt * (isReasoner ? 0.55 : 0.82));
    const ct = 120 + ((id * 97) % 1400);
    return {
      id,
      ts: nowSec - i * 9,
      request_id: (0x9a100000 + id * 7919).toString(16).padStart(12, '0'),
      user_id: users[id % users.length],
      key_id: keys[id % 2],
      model: models[isReasoner ? 1 : 0],
      outcome: isErr ? 'upstream_4xx' : 'success',
      stream: i % 5 !== 0,
      status: isErr ? 429 : 200,
      prompt_tokens: isErr ? 0 : pt,
      completion_tokens: isErr ? 0 : ct,
      cache_hit_tokens: isErr ? 0 : ch,
      cache_miss_tokens: isErr ? 0 : pt - ch,
      total_tokens: isErr ? 0 : pt + ct,
      ttft_ms: isErr ? 120 : 210 + ((id * 43) % 680),
      duration_ms: isErr ? 135 : 950 + ((id * 311) % 6500),
    };
  });

  return { realtime, stats, logs };
}
