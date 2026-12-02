import React from 'react';
import type { ConcurrencyPoint, RealtimeMetrics } from '../types';

interface Props {
  history: ConcurrencyPoint[];
  metrics: RealtimeMetrics | null;
}

export const RealtimeCharts: React.FC<Props> = ({ history, metrics }) => {
  const width = 560;
  const height = 180;
  const padL = 34;
  const padR = 12;
  const padT = 14;
  const padB = 24;
  const plotW = width - padL - padR;
  const plotH = height - padT - padB;

  const maxY = Math.max(
    4,
    ...history.map((p) => Math.max(p.inFlight, p.activeConns)),
  );
  const ceilY = Math.ceil(maxY * 1.15);

  const toX = (i: number) =>
    history.length <= 1
      ? padL + plotW
      : padL + (i / (history.length - 1)) * plotW;
  const toY = (v: number) => padT + plotH - (v / ceilY) * plotH;

  const inFlightLine = history
    .map((p, i) => `${i === 0 ? 'M' : 'L'}${toX(i).toFixed(1)},${toY(p.inFlight).toFixed(1)}`)
    .join(' ');
  const inFlightArea =
    history.length > 0
      ? `${inFlightLine} L${toX(history.length - 1).toFixed(1)},${(padT + plotH).toFixed(1)} L${toX(0).toFixed(1)},${(padT + plotH).toFixed(1)} Z`
      : '';
  const connLine = history
    .map((p, i) => `${i === 0 ? 'M' : 'L'}${toX(i).toFixed(1)},${toY(p.activeConns).toFixed(1)}`)
    .join(' ');

  const gridTicks = [0, 0.25, 0.5, 0.75, 1];
  const buckets = metrics?.ttft.buckets ?? [];
  const maxBucket = Math.max(1, ...buckets.map((b) => b.count));

  const outcomes = metrics?.outcomes ?? {};
  const outcomeEntries = [
    { key: 'success', label: '2xx 成功', color: '#10b981' },
    { key: 'upstream_4xx', label: '4xx 上游', color: '#f59e0b' },
    { key: 'upstream_5xx', label: '5xx 上游', color: '#ef4444' },
    { key: 'timeout', label: '超时', color: '#f97316' },
    { key: 'gateway_error', label: '网关错误', color: '#e11d48' },
    { key: 'downstream_error', label: '客户端断连', color: '#64748b' },
  ];

  return (
    <div className="charts-grid">
      <section className="card">
        <div className="card-header">
          <div>
            <h3>实时并发趋势</h3>
            <span className="muted">近 {history.length} 个采样点 · 实时 In-Flight 与活跃连接</span>
          </div>
          <div className="legend">
            <span className="legend-item">
              <i className="dot dot-emerald" /> DeepSeek 并发流
            </span>
            <span className="legend-item">
              <i className="dot dot-cyan" /> 活跃 TCP 连接
            </span>
          </div>
        </div>
        <div className="svg-wrap">
          <svg viewBox={`0 0 ${width} ${height}`} className="chart-svg">
            <defs>
              <linearGradient id="inFlightGrad" x1="0" y1="0" x2="0" y2="1">
                <stop offset="0%" stopColor="#10b981" stopOpacity="0.32" />
                <stop offset="100%" stopColor="#10b981" stopOpacity="0.02" />
              </linearGradient>
            </defs>
            {gridTicks.map((t) => {
              const y = padT + plotH * (1 - t);
              const val = Math.round(ceilY * t);
              return (
                <g key={t}>
                  <line
                    x1={padL}
                    y1={y}
                    x2={width - padR}
                    y2={y}
                    stroke="#1e293b"
                    strokeDasharray="3 3"
                  />
                  <text x={padL - 6} y={y + 4} textAnchor="end" className="axis-label">
                    {val}
                  </text>
                </g>
              );
            })}
            {inFlightArea && <path d={inFlightArea} fill="url(#inFlightGrad)" />}
            {connLine && (
              <path
                d={connLine}
                fill="none"
                stroke="#38bdf8"
                strokeWidth="1.8"
                strokeDasharray="4 2"
              />
            )}
            {inFlightLine && (
              <path d={inFlightLine} fill="none" stroke="#10b981" strokeWidth="2.2" />
            )}
            {history.length > 0 && (
              <>
                <circle
                  cx={toX(history.length - 1)}
                  cy={toY(history[history.length - 1].inFlight)}
                  r="4"
                  fill="#10b981"
                />
                <text
                  x={padL}
                  y={height - 6}
                  className="axis-label"
                >
                  {new Date(history[0].ts).toLocaleTimeString()}
                </text>
                <text
                  x={width - padR}
                  y={height - 6}
                  textAnchor="end"
                  className="axis-label"
                >
                  {new Date(history[history.length - 1].ts).toLocaleTimeString()}
                </text>
              </>
            )}
          </svg>
        </div>
      </section>

      <section className="card">
        <div className="card-header">
          <div>
            <h3>TTFT 首字延迟分布 & 请求结果</h3>
            <span className="muted">
              均耗时 {metrics ? `${metrics.ttft.avg_ms.toFixed(1)} ms` : '—'} · 样本{' '}
              {metrics?.ttft.count ?? 0}
            </span>
          </div>
        </div>
        <div className="ttft-bars">
          {buckets.length === 0 ? (
            <div className="empty-inline">暂无延迟样本</div>
          ) : (
            buckets.map((b) => {
              const pct = Math.max(4, Math.round((b.count / maxBucket) * 100));
              return (
                <div className="ttft-col" key={b.le} title={`<= ${b.le}s: ${b.count} 次`}>
                  <span className="ttft-val mono">{b.count}</span>
                  <div className="ttft-track">
                    <div className="ttft-fill" style={{ height: `${b.count === 0 ? 2 : pct}%` }} />
                  </div>
                  <span className="ttft-label mono">{b.le === '+Inf' ? '>180s' : `≤${b.le}s`}</span>
                </div>
              );
            })
          )}
        </div>
        <div className="outcome-strip">
          {outcomeEntries.map((item) => (
            <div className="outcome-chip" key={item.key}>
              <span className="dot" style={{ background: item.color }} />
              <span className="outcome-name">{item.label}</span>
              <span className="mono outcome-count">{outcomes[item.key] ?? 0}</span>
            </div>
          ))}
        </div>
      </section>
    </div>
  );
};
