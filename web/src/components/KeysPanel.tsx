import React, { useState } from 'react';
import { Plus, Power, Trash2, AlertTriangle, CheckCircle2, Clock } from 'lucide-react';
import type { UpstreamKeyStatus } from '../types';
import type { ConnectionConfig } from '../api';
import { createKey, deleteKey, patchKey } from '../api';

interface Props {
  keys: UpstreamKeyStatus[];
  conn: ConnectionConfig;
  compact?: boolean;
  onChanged: () => void;
  onNotify: (msg: string, isError?: boolean) => void;
}

export const KeysPanel: React.FC<Props> = ({
  keys,
  conn,
  compact = false,
  onChanged,
  onNotify,
}) => {
  const [showAdd, setShowAdd] = useState(false);
  const [name, setName] = useState('');
  const [id, setId] = useState('');
  const [baseUrl, setBaseUrl] = useState('https://api.deepseek.com/chat/completions');
  const [apiKey, setApiKey] = useState('');
  const [weight, setWeight] = useState(1);
  const [maxConcurrency, setMaxConcurrency] = useState(32);
  const [submitting, setSubmitting] = useState(false);

  const handleAdd = async (e: React.FormEvent) => {
    e.preventDefault();
    if (conn.demoMode) {
      onNotify('演示模式下不支持修改操作，请先连接真实后端', true);
      return;
    }
    if (!apiKey.trim()) {
      onNotify('请输入有效的上游 API Key', true);
      return;
    }
    setSubmitting(true);
    try {
      await createKey(conn, {
        id: id.trim() || undefined,
        name: name.trim() || id.trim() || 'DeepSeek Key',
        base_url: baseUrl.trim(),
        api_key: apiKey.trim(),
        weight: Math.max(1, weight),
        max_concurrency: Math.max(1, maxConcurrency),
        enabled: true,
      });
      setName('');
      setId('');
      setApiKey('');
      setShowAdd(false);
      onNotify('已添加上游 API Key 并实时生效');
      onChanged();
    } catch (err) {
      onNotify(`添加失败: ${(err as Error).message}`, true);
    } finally {
      setSubmitting(false);
    }
  };

  const handleToggle = async (k: UpstreamKeyStatus) => {
    if (conn.demoMode) {
      onNotify('演示模式下不支持修改操作', true);
      return;
    }
    try {
      await patchKey(conn, k.id, { enabled: !k.enabled });
      onNotify(`Key ${k.id} 已${k.enabled ? '禁用' : '启用'}`);
      onChanged();
    } catch (err) {
      onNotify(`操作失败: ${(err as Error).message}`, true);
    }
  };

  const handleDelete = async (k: UpstreamKeyStatus) => {
    if (conn.demoMode) {
      onNotify('演示模式下不支持修改操作', true);
      return;
    }
    if (!window.confirm(`确认删除上游 Key "${k.name}" (${k.id}) 吗？`)) return;
    try {
      await deleteKey(conn, k.id);
      onNotify(`已删除 Key ${k.id}`);
      onChanged();
    } catch (err) {
      onNotify(`删除失败: ${(err as Error).message}`, true);
    }
  };

  return (
    <section className="card">
      <div className="card-header">
        <div>
          <h3>{compact ? '多 API Key 实时负载' : '上游 API Key 池管理'}</h3>
          <span className="muted">
            共 {keys.length} 把 Key · 粘性路由优先命中 Prompt Cache，过载/429 自动故障切换
          </span>
        </div>
        {!compact && (
          <button className="btn btn-primary" onClick={() => setShowAdd((v) => !v)}>
            <Plus size={14} /> 新增 API Key
          </button>
        )}
      </div>

      {showAdd && !compact && (
        <form className="inline-form" onSubmit={handleAdd}>
          <div className="form-grid">
            <label>
              名称
              <input
                className="input"
                placeholder="例如: DeepSeek 主力 A"
                value={name}
                onChange={(e) => setName(e.target.value)}
                required
              />
            </label>
            <label>
              自定义 ID (可选)
              <input
                className="input mono"
                placeholder="留空自动生成"
                value={id}
                onChange={(e) => setId(e.target.value)}
              />
            </label>
            <label>
              API Key (仅服务端存储，接口脱敏)
              <input
                className="input mono"
                type="password"
                placeholder="sk-..."
                value={apiKey}
                onChange={(e) => setApiKey(e.target.value)}
                required
              />
            </label>
            <label>
              上游 Endpoint
              <input
                className="input mono"
                value={baseUrl}
                onChange={(e) => setBaseUrl(e.target.value)}
                required
              />
            </label>
            <label>
              权重
              <input
                className="input mono"
                type="number"
                min={1}
                value={weight}
                onChange={(e) => setWeight(Number(e.target.value))}
              />
            </label>
            <label>
              最大并发数
              <input
                className="input mono"
                type="number"
                min={1}
                value={maxConcurrency}
                onChange={(e) => setMaxConcurrency(Number(e.target.value))}
              />
            </label>
          </div>
          <div className="form-actions">
            <button type="button" className="btn btn-ghost" onClick={() => setShowAdd(false)}>
              取消
            </button>
            <button type="submit" className="btn btn-primary" disabled={submitting}>
              {submitting ? '提交中...' : '确认添加'}
            </button>
          </div>
        </form>
      )}

      <div className="table-wrap">
        <table className="data-table">
          <thead>
            <tr>
              <th>Key / ID</th>
              <th>脱敏密钥</th>
              <th>健康状态</th>
              <th>实时并发负载</th>
              <th className="num">权重</th>
              <th className="num">累计请求</th>
              <th className="num">429 / 错误</th>
              {!compact && <th className="num">操作</th>}
            </tr>
          </thead>
          <tbody>
            {keys.length === 0 ? (
              <tr>
                <td colSpan={compact ? 7 : 8} className="empty-cell">
                  暂未配置上游 API Key
                </td>
              </tr>
            ) : (
              keys.map((k) => {
                const pct =
                  k.max_concurrency > 0
                    ? Math.min(100, Math.round((k.in_flight / k.max_concurrency) * 100))
                    : 0;
                return (
                  <tr key={k.id}>
                    <td>
                      <div className="primary-cell">{k.name}</div>
                      <div className="sub-cell mono">{k.id}</div>
                    </td>
                    <td className="mono muted">{k.masked_key}</td>
                    <td>
                      {!k.enabled ? (
                        <span className="badge badge-muted">已禁用</span>
                      ) : k.cooling_down ? (
                        <span className="badge badge-warn" title={k.last_error}>
                          <Clock size={12} /> 冷却 {(k.cooldown_remaining_ms / 1000).toFixed(1)}s
                        </span>
                      ) : (
                        <span className="badge badge-ok">
                          <CheckCircle2 size={12} /> 健康
                        </span>
                      )}
                      {k.last_error && (
                        <div className="sub-cell text-warn" title={k.last_error}>
                          <AlertTriangle size={11} /> {k.last_error.slice(0, 32)}
                        </div>
                      )}
                    </td>
                    <td style={{ minWidth: 160 }}>
                      <div className="bar-label mono">
                        <span>
                          {k.in_flight} / {k.max_concurrency}
                        </span>
                        <span className="muted">{pct}%</span>
                      </div>
                      <div className="progress-track">
                        <div
                          className={`progress-fill ${pct >= 85 ? 'fill-warn' : 'fill-emerald'}`}
                          style={{ width: `${pct}%` }}
                        />
                      </div>
                    </td>
                    <td className="num mono">{k.weight}</td>
                    <td className="num mono">{k.total_requests.toLocaleString()}</td>
                    <td className="num mono">
                      <span className={k.total_429s > 0 ? 'text-warn' : 'muted'}>
                        {k.total_429s}
                      </span>{' '}
                      /{' '}
                      <span className={k.total_errors > 0 ? 'text-err' : 'muted'}>
                        {k.total_errors}
                      </span>
                    </td>
                    {!compact && (
                      <td className="num">
                        <div className="row-actions">
                          <button
                            className="btn-icon"
                            title={k.enabled ? '禁用' : '启用'}
                            onClick={() => handleToggle(k)}
                          >
                            <Power size={14} />
                          </button>
                          <button
                            className="btn-icon danger"
                            title="删除"
                            onClick={() => handleDelete(k)}
                          >
                            <Trash2 size={14} />
                          </button>
                        </div>
                      </td>
                    )}
                  </tr>
                );
              })
            )}
          </tbody>
        </table>
      </div>
    </section>
  );
};
