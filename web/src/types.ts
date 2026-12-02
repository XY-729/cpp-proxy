export interface TtftBucket {
  le: string;
  cumulative: number;
  count: number;
}

export interface RealtimeMetrics {
  connections_total: number;
  active_connections: number;
  header_timeouts_total: number;
  deepseek_in_flight: number;
  deepseek_retries_total: number;
  auth_rejected_total: number;
  rate_limited_total: number;
  tokens: {
    prompt: number;
    completion: number;
    cache_hit: number;
  };
  outcomes: Record<string, number>;
  duration: {
    count: number;
    avg_ms: number;
  };
  ttft: {
    count: number;
    avg_ms: number;
    buckets: TtftBucket[];
  };
}

export interface UpstreamKeyStatus {
  id: string;
  name: string;
  base_url: string;
  masked_key: string;
  weight: number;
  max_concurrency: number;
  enabled: boolean;
  cooling_down: boolean;
  cooldown_remaining_ms: number;
  in_flight: number;
  total_requests: number;
  total_errors: number;
  total_429s: number;
  last_error: string;
}

export interface UserStatus {
  id: string;
  name: string;
  key_prefix: string;
  enabled: boolean;
  max_concurrency: number;
  rpm_limit: number;
  token_quota: number;
  tokens_used: number;
  allowed_models: string[];
  in_flight: number;
}

export interface RealtimeSnapshot {
  ts_ms: number;
  storage_enabled: boolean;
  metrics: RealtimeMetrics;
  keys: UpstreamKeyStatus[];
  users: UserStatus[];
}

export interface StatsBucket {
  requests: number;
  prompt_tokens: number;
  completion_tokens: number;
  cache_hit_tokens: number;
  cache_miss_tokens: number;
  total_tokens: number;
  avg_ttft_ms: number;
  avg_duration_ms: number;
  user_id?: string;
  key_id?: string;
  model?: string;
}

export interface StatsResponse {
  storage_enabled?: boolean;
  totals: StatsBucket;
  by_user?: StatsBucket[];
  by_key?: StatsBucket[];
  by_model?: StatsBucket[];
  keys_summary?: UpstreamKeyStatus[];
}

export interface UsageLog {
  id: number;
  ts: number;
  request_id: string;
  user_id: string;
  key_id: string;
  model: string;
  outcome: string;
  stream: boolean;
  status: number;
  prompt_tokens: number;
  completion_tokens: number;
  cache_hit_tokens: number;
  cache_miss_tokens: number;
  total_tokens: number;
  ttft_ms: number;
  duration_ms: number;
}

export interface ConcurrencyPoint {
  ts: number;
  inFlight: number;
  activeConns: number;
  rps: number;
}
