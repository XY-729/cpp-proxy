import React from 'react';
import { RefreshCw, ChevronLeft, ChevronRight, Radio, FileJson } from 'lucide-react';
import type { UsageLog, UpstreamKeyStatus, UserStatus } from '../types';

interface Props {
  logs: UsageLog[];
  users: UserStatus[];
  keys: UpstreamKeyStatus[];
  filterUser: string;
  filterKey: string;
  page: number;
  pageSize: number;
  loading: boolean;
  storageEnabled: boolean;
  compact?: boolean;
  onFilterUserChange: (v: string) => void;
  onFilterKeyChange: (v: string) => void;
  onPageChange: (p: number) => void;
  onPageSizeChange: (s: number) => void;
  onRefresh: () => void;
}

function formatTime(tsSec: number): string {
  if (!tsSec) return '—';
  return new Date(tsSec * 1000).toLocaleString('zh-CN', {
    hour12: false,
    month: '2-digit',
    day: '2-digit',
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit',
  });
}

function statusClass(status: number, outcome: string): string {
  if (status >= 200 && status < 300 && outcome === 'success') return 'badge badge-ok';
  if (status === 429 || outcome === 'timeout') return 'badge badge-warn';
  return 'badge badge-err';
}

export const LogsPanel: React.FC<Props> = ({
  logs,
  users,
  keys,
  filterUser,
  filterKey,
  page,
  pageSize,
  loading,
  storageEnabled,
  compact = false,
  onFilterUserChange,
  onFilterKeyChange,
  onPageChange,
  onPageSizeChange,
  onRefresh,
}) => {
  return (
    <section className="card">
      <div className="card-header">
        <div>
          <h3>{compact ? '最近调用记录' : '调用记录明细 (SQLite WAL)'}</h3>
          <span className="muted">
            {storageEnabled
              ? `展示 ${logs.length} 条记录 · 含首字延迟 (TTFT)、总耗时与 Prompt Cache 命中`
              : '未配置 db_path，持久化调用日志未启用'}
          </span>
        </div>
        <div className="toolbar">
          {!compact && (
            <>
              <select
                className="input-sm"
                value={filterUser}
                onChange={(e) => {
                  onFilterUserChange(e.target.value);
                  onPageChange(0);
                }}
              >
                <option value="">全部用户</option>
                {users.map((u) => (
                  <option key={u.id} value={u.id}>
                    {u.name} ({u.id})
                  </option>
                ))}
              </select>
              <select
                className="input-sm"
                value={filterKey}
                onChange={(e) => {
                  onFilterKeyChange(e.target.value);
                  onPageChange(0);
                }}
              >
                <option value="">全部 API Key</option>
                {keys.map((k) => (
                  <option key={k.id} value={k.id}>
                    {k.name} ({k.id})
                  </option>
                ))}
              </select>
              <select
                className="input-sm"
                value={pageSize}
                onChange={(e) => {
                  onPageSizeChange(Number(e.target.value));
                  onPageChange(0);
                }}
              >
                <option value={25}>25 条/页</option>
                <option value={50}>50 条/页</option>
                <option value={100}>100 条/页</option>
              </select>
            </>
          )}
          <button className="btn btn-ghost" onClick={onRefresh} disabled={loading}>
            <RefreshCw size={14} className={loading ? 'spin' : ''} /> 刷新
          </button>
        </div>
      </div>

      <div className="table-wrap">
        <table className="data-table">
          <thead>
            <tr>
              <th>时间</th>
              <th>Request ID</th>
              <th>用户</th>
              <th>API Key</th>
              <th>模型 / 模式</th>
              <th>状态</th>
              <th className="num">TTFT</th>
              <th className="num">总耗时</th>
              <th className="num">Prompt / Comp</th>
              <th className="num">缓存命中</th>
            </tr>
          </thead>
          <tbody>
            {logs.length === 0 ? (
              <tr>
                <td colSpan={10} className="empty-cell">
                  暂无调用记录
                </td>
              </tr>
            ) : (
              logs.map((row) => {
                const hitRate =
                  row.prompt_tokens > 0
                    ? Math.round((row.cache_hit_tokens / row.prompt_tokens) * 100)
                    : 0;
                return (
                  <tr key={row.id}>
                    <td className="mono nowrap">{formatTime(row.ts)}</td>
                    <td className="mono muted">{row.request_id.slice(0, 12)}</td>
                    <td>{row.user_id || <span className="muted">anonymous</span>}</td>
                    <td className="mono">{row.key_id || '—'}</td>
                    <td>
                      <div className="model-cell">
                        <span className="mono">{row.model || '—'}</span>
                        <span className={row.stream ? 'tag tag-sse' : 'tag tag-json'}>
                          {row.stream ? (
                            <>
                              <Radio size={11} /> SSE
                            </>
                          ) : (
                            <>
                              <FileJson size={11} /> JSON
                            </>
                          )}
                        </span>
                      </div>
                    </td>
                    <td>
                      <span className={statusClass(row.status, row.outcome)}>
                        {row.status || 'ERR'} · {row.outcome}
                      </span>
                    </td>
                    <td className="num mono">{row.ttft_ms} ms</td>
                    <td className="num mono">{row.duration_ms} ms</td>
                    <td className="num mono">
                      {row.prompt_tokens.toLocaleString()} / {row.completion_tokens.toLocaleString()}
                    </td>
                    <td className="num mono">
                      {row.prompt_tokens > 0 ? (
                        <span className={hitRate >= 50 ? 'text-emerald' : 'muted'}>
                          {row.cache_hit_tokens.toLocaleString()} ({hitRate}%)
                        </span>
                      ) : (
                        '—'
                      )}
                    </td>
                  </tr>
                );
              })
            )}
          </tbody>
        </table>
      </div>

      {!compact && (
        <div className="pagination">
          <span className="muted">第 {page + 1} 页</span>
          <div className="toolbar">
            <button
              className="btn btn-ghost"
              disabled={page === 0}
              onClick={() => onPageChange(Math.max(0, page - 1))}
            >
              <ChevronLeft size={14} /> 上一页
            </button>
            <button
              className="btn btn-ghost"
              disabled={logs.length < pageSize}
              onClick={() => onPageChange(page + 1)}
            >
              下一页 <ChevronRight size={14} />
            </button>
          </div>
        </div>
      )}
    </section>
  );
};
