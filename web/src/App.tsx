import React, { useCallback, useEffect, useRef, useState } from 'react';
import {
  Activity,
  Cpu,
  Database,
  Key,
  Layers,
  Pause,
  Play,
  Settings2,
  ShieldAlert,
  Sparkles,
  Users,
  Zap,
} from 'lucide-react';
import type {
  ConcurrencyPoint,
  RealtimeSnapshot,
  StatsResponse,
  UsageLog,
} from './types';
import {
  ApiError,
  fetchLogs,
  fetchRealtime,
  fetchStats,
  generateDemoData,
  loadConnectionConfig,
  saveConnectionConfig,
  type ConnectionConfig,
} from './api';
import { RealtimeCharts } from './components/RealtimeCharts';
import { LogsPanel } from './components/LogsPanel';
import { KeysPanel } from './components/KeysPanel';
import { UsersPanel } from './components/UsersPanel';

type Tab = 'overview' | 'logs' | 'keys' | 'users';

function formatCompact(n: number): string {
  if (n >= 1_000_000) return `${(n / 1_000_000).toFixed(2)}M`;
  if (n >= 1_000) return `${(n / 1_000).toFixed(1)}K`;
  return String(n);
}

export default function App() {
  const [conn, setConn] = useState<ConnectionConfig>(() => loadConnectionConfig());
  const [showSettings, setShowSettings] = useState<boolean>(() => !loadConnectionConfig().adminToken && !loadConnectionConfig().demoMode);
  const [draftBaseUrl, setDraftBaseUrl] = useState(conn.baseUrl);
  const [draftToken, setDraftToken] = useState(conn.adminToken);

  const [tab, setTab] = useState<Tab>('overview');
  const [pollMs, setPollMs] = useState<number>(2000);
  const [paused, setPaused] = useState<boolean>(false);

  const [realtime, setRealtime] = useState<RealtimeSnapshot | null>(null);
  const [stats, setStats] = useState<StatsResponse | null>(null);
  const [logs, setLogs] = useState<UsageLog[]>([]);
  const [history, setHistory] = useState<ConcurrencyPoint[]>([]);

  const [filterUser, setFilterUser] = useState('');
  const [filterKey, setFilterKey] = useState('');
  const [page, setPage] = useState(0);
  const [pageSize, setPageSize] = useState(25);

  const [connected, setConnected] = useState(false);
  const [errorBanner, setErrorBanner] = useState<string | null>(null);
  const [loadingLogs, setLoadingLogs] = useState(false);
  const [toast, setToast] = useState<{ msg: string; isError?: boolean } | null>(null);

  const lastTotalReqRef = useRef<{ ts: number; count: number } | null>(null);

  const notify = useCallback((msg: string, isError = false) => {
    setToast({ msg, isError });
    setTimeout(() => setToast(null), 3200);
  }, []);

  const pollOnce = useCallback(async () => {
    if (conn.demoMode) {
      const demo = generateDemoData();
      setRealtime(demo.realtime);
      setStats(demo.stats);
      setLogs(
        demo.logs.filter(
          (l) =>
            (!filterUser || l.user_id === filterUser) &&
            (!filterKey || l.key_id === filterKey),
        ),
      );
      setConnected(true);
      setErrorBanner(null);
      setHistory((prev) => [
        ...prev.slice(-59),
        {
          ts: demo.realtime.ts_ms,
          inFlight: demo.realtime.metrics.deepseek_in_flight,
          activeConns: demo.realtime.metrics.active_connections,
          rps: 2.4,
        },
      ]);
      return;
    }

    if (!conn.adminToken) {
      setConnected(false);
      setErrorBanner('请输入 Admin Token 连接后端，或点击右上角“演示模式”先预览界面');
      return;
    }

    try {
      setLoadingLogs(true);
      const [rt, st, lg] = await Promise.all([
        fetchRealtime(conn),
        fetchStats(conn, 0),
        fetchLogs(conn, {
          limit: tab === 'overview' ? 10 : pageSize,
          offset: tab === 'overview' ? 0 : page * pageSize,
          userId: tab === 'logs' ? filterUser : undefined,
          keyId: tab === 'logs' ? filterKey : undefined,
        }),
      ]);
      setRealtime(rt);
      setStats(st);
      setLogs(lg.logs ?? []);
      setConnected(true);
      setErrorBanner(null);

      const nowCount = rt.metrics.duration.count;
      let rps = 0;
      if (lastTotalReqRef.current && rt.ts_ms > lastTotalReqRef.current.ts) {
        rps =
          ((nowCount - lastTotalReqRef.current.count) * 1000) /
          (rt.ts_ms - lastTotalReqRef.current.ts);
      }
      lastTotalReqRef.current = { ts: rt.ts_ms, count: nowCount };

      setHistory((prev) => [
        ...prev.slice(-59),
        {
          ts: rt.ts_ms,
          inFlight: rt.metrics.deepseek_in_flight,
          activeConns: rt.metrics.active_connections,
          rps: Math.max(0, rps),
        },
      ]);
    } catch (err) {
      setConnected(false);
      if (err instanceof ApiError && err.status === 401) {
        setErrorBanner('Admin Token 校验失败 (401)，请点击右上角“连接配置”检查令牌');
      } else {
        setErrorBanner(`无法连接网关 ${conn.baseUrl}: ${(err as Error).message}`);
      }
    } finally {
      setLoadingLogs(false);
    }
  }, [conn, tab, page, pageSize, filterUser, filterKey]);

  useEffect(() => {
    void pollOnce();
  }, [pollOnce]);

  useEffect(() => {
    if (paused) return;
    const timer = window.setInterval(() => {
      void pollOnce();
    }, pollMs);
    return () => window.clearInterval(timer);
  }, [paused, pollMs, pollOnce]);

  const applySettings = (e: React.FormEvent) => {
    e.preventDefault();
    const next: ConnectionConfig = {
      baseUrl: draftBaseUrl.trim() || conn.baseUrl,
      adminToken: draftToken.trim(),
      demoMode: false,
    };
    saveConnectionConfig(next);
    setHistory([]);
    lastTotalReqRef.current = null;
    setConn(next);
    setShowSettings(false);
    notify('已更新网关连接配置');
  };

  const toggleDemo = () => {
    const next: ConnectionConfig = { ...conn, demoMode: !conn.demoMode };
    saveConnectionConfig(next);
    setHistory([]);
    lastTotalReqRef.current = null;
    setConn(next);
    setShowSettings(false);
    notify(next.demoMode ? '已切换到本地演示数据模式' : '已切回真实网关模式');
  };

  const m = realtime?.metrics;
  const promptTotal = m?.tokens.prompt ?? stats?.totals.prompt_tokens ?? 0;
  const cacheHitTotal = m?.tokens.cache_hit ?? stats?.totals.cache_hit_tokens ?? 0;
  const compTotal = m?.tokens.completion ?? stats?.totals.completion_tokens ?? 0;
  const cacheHitRate = promptTotal > 0 ? ((cacheHitTotal / promptTotal) * 100).toFixed(1) : '0.0';

  const keys = realtime?.keys ?? [];
  const users = realtime?.users ?? [];
  const healthyKeys = keys.filter((k) => k.enabled && !k.cooling_down).length;

  return (
    <div className="app-shell">
      <header className="topbar">
        <div className="brand">
          <div className="brand-icon">
            <Zap size={18} />
          </div>
          <div>
            <div className="brand-title">cpp-proxy</div>
            <div className="brand-sub">DeepSeek 高并发多 Key 网关控制台</div>
          </div>
          <span
            className={`status-pill ${
              conn.demoMode ? 'pill-demo' : connected ? 'pill-live' : 'pill-offline'
            }`}
          >
            <i className="pulse-dot" />
            {conn.demoMode ? '演示模式' : connected ? '实时在线' : '未连接'}
          </span>
        </div>

        <div className="topbar-controls">
          <select
            className="input-sm"
            value={pollMs}
            onChange={(e) => setPollMs(Number(e.target.value))}
            title="轮询频率"
          >
            <option value={1000}>1s 刷新</option>
            <option value={2000}>2s 刷新</option>
            <option value={5000}>5s 刷新</option>
          </select>
          <button
            className="btn btn-ghost"
            onClick={() => setPaused((p) => !p)}
            title={paused ? '恢复实时轮询' : '暂停刷新'}
          >
            {paused ? <Play size={14} /> : <Pause size={14} />}
            {paused ? '继续' : '暂停'}
          </button>
          <button
            className={`btn ${conn.demoMode ? 'btn-primary' : 'btn-ghost'}`}
            onClick={toggleDemo}
          >
            <Sparkles size={14} /> {conn.demoMode ? '退出演示' : '演示模式'}
          </button>
          <button className="btn btn-ghost" onClick={() => setShowSettings((s) => !s)}>
            <Settings2 size={14} /> 连接配置
          </button>
        </div>
      </header>

      {showSettings && (
        <form className="settings-drawer" onSubmit={applySettings}>
          <div className="settings-row">
            <label>
              网关地址 (Base URL)
              <input
                className="input mono"
                value={draftBaseUrl}
                onChange={(e) => setDraftBaseUrl(e.target.value)}
                placeholder="http://192.168.60.131:8080"
              />
            </label>
            <label>
              Admin Token (`admin_token` / `CPP_PROXY_ADMIN_TOKEN`)
              <input
                className="input mono"
                type="password"
                value={draftToken}
                onChange={(e) => setDraftToken(e.target.value)}
                placeholder="输入配置文件里的 admin_token"
              />
            </label>
            <div className="settings-btns">
              <button type="submit" className="btn btn-primary">
                保存并连接
              </button>
              <button
                type="button"
                className="btn btn-ghost"
                onClick={() => setShowSettings(false)}
              >
                收起
              </button>
            </div>
          </div>
        </form>
      )}

      {errorBanner && (
        <div className="alert-banner">
          <ShieldAlert size={16} />
          <span>{errorBanner}</span>
        </div>
      )}

      <main className="main-content">
        {/* Top KPI Cards */}
        <section className="kpi-grid">
          <div className="kpi-card">
            <div className="kpi-top">
              <span>DeepSeek 实时并发 (In-Flight)</span>
              <Activity size={16} className="text-emerald" />
            </div>
            <div className="kpi-value mono">{m?.deepseek_in_flight ?? 0}</div>
            <div className="kpi-meta">
              活跃 TCP 连接 <strong className="mono">{m?.active_connections ?? 0}</strong> · 累计{' '}
              <span className="mono">{formatCompact(m?.connections_total ?? 0)}</span>
            </div>
          </div>

          <div className="kpi-card">
            <div className="kpi-top">
              <span>健康 API Key / 故障重试</span>
              <Key size={16} className="text-cyan" />
            </div>
            <div className="kpi-value mono">
              {healthyKeys} <span className="kpi-denom">/ {keys.length}</span>
            </div>
            <div className="kpi-meta">
              首字节前切换重试 <strong className="mono">{m?.deepseek_retries_total ?? 0}</strong> ·
              限流 <span className="mono">{m?.rate_limited_total ?? 0}</span> · 拒登{' '}
              <span className="mono">{m?.auth_rejected_total ?? 0}</span>
            </div>
          </div>

          <div className="kpi-card">
            <div className="kpi-top">
              <span>平均首字延迟 (TTFT)</span>
              <Cpu size={16} className="text-amber" />
            </div>
            <div className="kpi-value mono">
              {m ? `${m.ttft.avg_ms.toFixed(0)} ms` : '—'}
            </div>
            <div className="kpi-meta">
              平均总耗时 <strong className="mono">{m ? `${m.duration.avg_ms.toFixed(0)} ms` : '—'}</strong> ·
              请求数 <span className="mono">{(m?.duration.count ?? 0).toLocaleString()}</span>
            </div>
          </div>

          <div className="kpi-card">
            <div className="kpi-top">
              <span>Prompt Cache 命中率</span>
              <Database size={16} className="text-emerald" />
            </div>
            <div className="kpi-value mono">{cacheHitRate}%</div>
            <div className="kpi-meta">
              输入 <strong className="mono">{formatCompact(promptTotal)}</strong> · 命中{' '}
              <strong className="mono text-emerald">{formatCompact(cacheHitTotal)}</strong> · 输出{' '}
              <span className="mono">{formatCompact(compTotal)}</span>
            </div>
          </div>
        </section>

        {/* Navigation Tabs */}
        <nav className="tabs">
          <button
            className={`tab-btn ${tab === 'overview' ? 'active' : ''}`}
            onClick={() => setTab('overview')}
          >
            <Layers size={15} /> 实时概览
          </button>
          <button
            className={`tab-btn ${tab === 'logs' ? 'active' : ''}`}
            onClick={() => setTab('logs')}
          >
            <Database size={15} /> 调用记录
          </button>
          <button
            className={`tab-btn ${tab === 'keys' ? 'active' : ''}`}
            onClick={() => setTab('keys')}
          >
            <Key size={15} /> API Key 池 ({keys.length})
          </button>
          <button
            className={`tab-btn ${tab === 'users' ? 'active' : ''}`}
            onClick={() => setTab('users')}
          >
            <Users size={15} /> 用户与配额 ({users.length})
          </button>
        </nav>

        {tab === 'overview' && (
          <div className="stack">
            <RealtimeCharts history={history} metrics={m ?? null} />
            <KeysPanel
              keys={keys}
              conn={conn}
              compact
              onChanged={pollOnce}
              onNotify={notify}
            />
            <LogsPanel
              logs={logs}
              users={users}
              keys={keys}
              filterUser={filterUser}
              filterKey={filterKey}
              page={0}
              pageSize={10}
              loading={loadingLogs}
              storageEnabled={realtime?.storage_enabled ?? false}
              compact
              onFilterUserChange={setFilterUser}
              onFilterKeyChange={setFilterKey}
              onPageChange={setPage}
              onPageSizeChange={setPageSize}
              onRefresh={pollOnce}
            />
          </div>
        )}

        {tab === 'logs' && (
          <LogsPanel
            logs={logs}
            users={users}
            keys={keys}
            filterUser={filterUser}
            filterKey={filterKey}
            page={page}
            pageSize={pageSize}
            loading={loadingLogs}
            storageEnabled={realtime?.storage_enabled ?? false}
            onFilterUserChange={setFilterUser}
            onFilterKeyChange={setFilterKey}
            onPageChange={setPage}
            onPageSizeChange={setPageSize}
            onRefresh={pollOnce}
          />
        )}

        {tab === 'keys' && (
          <KeysPanel keys={keys} conn={conn} onChanged={pollOnce} onNotify={notify} />
        )}

        {tab === 'users' && (
          <UsersPanel users={users} conn={conn} onChanged={pollOnce} onNotify={notify} />
        )}
      </main>

      {toast && (
        <div className={`toast ${toast.isError ? 'toast-err' : 'toast-ok'}`}>{toast.msg}</div>
      )}
    </div>
  );
}
