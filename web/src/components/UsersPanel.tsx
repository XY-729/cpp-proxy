import React, { useState } from 'react';
import { Plus, Power, Trash2, KeyRound, Copy, Check } from 'lucide-react';
import type { UserStatus } from '../types';
import type { ConnectionConfig } from '../api';
import { createUser, deleteUser, patchUser } from '../api';

interface Props {
  users: UserStatus[];
  conn: ConnectionConfig;
  onChanged: () => void;
  onNotify: (msg: string, isError?: boolean) => void;
}

export const UsersPanel: React.FC<Props> = ({ users, conn, onChanged, onNotify }) => {
  const [showAdd, setShowAdd] = useState(false);
  const [name, setName] = useState('');
  const [id, setId] = useState('');
  const [maxConcurrency, setMaxConcurrency] = useState(8);
  const [rpmLimit, setRpmLimit] = useState(60);
  const [tokenQuota, setTokenQuota] = useState(1000000);
  const [modelsText, setModelsText] = useState('deepseek-chat, deepseek-reasoner');
  const [submitting, setSubmitting] = useState(false);
  const [issuedSecret, setIssuedSecret] = useState<{ label: string; key: string } | null>(null);
  const [copied, setCopied] = useState(false);

  const handleCreate = async (e: React.FormEvent) => {
    e.preventDefault();
    if (conn.demoMode) {
      onNotify('演示模式下不支持创建用户，请先连接真实后端', true);
      return;
    }
    setSubmitting(true);
    try {
      const allowedModels = modelsText
        .split(',')
        .map((s) => s.trim())
        .filter(Boolean);
      const res = await createUser(conn, {
        id: id.trim() || undefined,
        name: name.trim(),
        max_concurrency: maxConcurrency,
        rpm_limit: rpmLimit,
        token_quota: tokenQuota,
        allowed_models: allowedModels,
        enabled: true,
      });
      setIssuedSecret({ label: `用户 ${res.name} (${res.id}) 的虚拟 API Key`, key: res.api_key });
      setName('');
      setId('');
      setShowAdd(false);
      onNotify(`已创建用户 ${res.name}`);
      onChanged();
    } catch (err) {
      onNotify(`创建失败: ${(err as Error).message}`, true);
    } finally {
      setSubmitting(false);
    }
  };

  const handleRotate = async (u: UserStatus) => {
    if (conn.demoMode) {
      onNotify('演示模式下不支持轮换 Key', true);
      return;
    }
    if (!window.confirm(`确认轮换 "${u.name}" 的虚拟 Key？旧 Key 将立即失效！`)) return;
    try {
      const res = await patchUser(conn, u.id, { rotate_key: true });
      if (res.api_key) {
        setIssuedSecret({ label: `用户 ${u.name} 的新虚拟 API Key`, key: res.api_key });
      }
      onNotify(`已轮换用户 ${u.id} 的虚拟 Key`);
      onChanged();
    } catch (err) {
      onNotify(`轮换失败: ${(err as Error).message}`, true);
    }
  };

  const handleToggle = async (u: UserStatus) => {
    if (conn.demoMode) {
      onNotify('演示模式下不支持修改操作', true);
      return;
    }
    try {
      await patchUser(conn, u.id, { enabled: !u.enabled });
      onNotify(`用户 ${u.id} 已${u.enabled ? '禁用' : '启用'}`);
      onChanged();
    } catch (err) {
      onNotify(`操作失败: ${(err as Error).message}`, true);
    }
  };

  const handleDelete = async (u: UserStatus) => {
    if (conn.demoMode) {
      onNotify('演示模式下不支持删除操作', true);
      return;
    }
    if (!window.confirm(`确认删除用户 "${u.name}" (${u.id})？`)) return;
    try {
      await deleteUser(conn, u.id);
      onNotify(`已删除用户 ${u.id}`);
      onChanged();
    } catch (err) {
      onNotify(`删除失败: ${(err as Error).message}`, true);
    }
  };

  const copySecret = async () => {
    if (!issuedSecret) return;
    await navigator.clipboard.writeText(issuedSecret.key);
    setCopied(true);
    setTimeout(() => setCopied(false), 1800);
  };

  return (
    <section className="card">
      <div className="card-header">
        <div>
          <h3>多用户虚拟 Key 与配额管理</h3>
          <span className="muted">
            共 {users.length} 个用户 · 支持单用户并发上限、RPM 限流、模型白名单与 Token 总额度
          </span>
        </div>
        <button className="btn btn-primary" onClick={() => setShowAdd((v) => !v)}>
          <Plus size={14} /> 新建用户
        </button>
      </div>

      {issuedSecret && (
        <div className="secret-banner">
          <div>
            <strong>{issuedSecret.label}（仅此一次明文展示，请妥善保存）</strong>
            <div className="secret-code mono">{issuedSecret.key}</div>
          </div>
          <div className="toolbar">
            <button className="btn btn-primary" onClick={copySecret}>
              {copied ? <Check size={14} /> : <Copy size={14} />} {copied ? '已复制' : '复制 Key'}
            </button>
            <button className="btn btn-ghost" onClick={() => setIssuedSecret(null)}>
              关闭
            </button>
          </div>
        </div>
      )}

      {showAdd && (
        <form className="inline-form" onSubmit={handleCreate}>
          <div className="form-grid">
            <label>
              用户名称
              <input
                className="input"
                placeholder="例如: 张三"
                value={name}
                onChange={(e) => setName(e.target.value)}
                required
              />
            </label>
            <label>
              用户 ID (可选)
              <input
                className="input mono"
                placeholder="留空自动生成"
                value={id}
                onChange={(e) => setId(e.target.value)}
              />
            </label>
            <label>
              最大并发 (0=不限)
              <input
                className="input mono"
                type="number"
                min={0}
                value={maxConcurrency}
                onChange={(e) => setMaxConcurrency(Number(e.target.value))}
              />
            </label>
            <label>
              RPM 限流 (0=不限)
              <input
                className="input mono"
                type="number"
                min={0}
                value={rpmLimit}
                onChange={(e) => setRpmLimit(Number(e.target.value))}
              />
            </label>
            <label>
              Token 总额度 (0=不限)
              <input
                className="input mono"
                type="number"
                min={0}
                value={tokenQuota}
                onChange={(e) => setTokenQuota(Number(e.target.value))}
              />
            </label>
            <label>
              模型白名单 (逗号分隔，空=全部)
              <input
                className="input mono"
                value={modelsText}
                onChange={(e) => setModelsText(e.target.value)}
              />
            </label>
          </div>
          <div className="form-actions">
            <button type="button" className="btn btn-ghost" onClick={() => setShowAdd(false)}>
              取消
            </button>
            <button type="submit" className="btn btn-primary" disabled={submitting}>
              {submitting ? '签发中...' : '创建并生成虚拟 Key'}
            </button>
          </div>
        </form>
      )}

      <div className="table-wrap">
        <table className="data-table">
          <thead>
            <tr>
              <th>用户</th>
              <th>虚拟 Key 前缀</th>
              <th>状态</th>
              <th>实时并发</th>
              <th className="num">RPM 上限</th>
              <th>Token 配额使用</th>
              <th>允许模型</th>
              <th className="num">操作</th>
            </tr>
          </thead>
          <tbody>
            {users.length === 0 ? (
              <tr>
                <td colSpan={8} className="empty-cell">
                  暂无用户
                </td>
              </tr>
            ) : (
              users.map((u) => {
                const quotaPct =
                  u.token_quota > 0
                    ? Math.min(100, Math.round((u.tokens_used / u.token_quota) * 100))
                    : 0;
                return (
                  <tr key={u.id}>
                    <td>
                      <div className="primary-cell">{u.name}</div>
                      <div className="sub-cell mono">{u.id}</div>
                    </td>
                    <td className="mono muted">{u.key_prefix}***</td>
                    <td>
                      <span className={u.enabled ? 'badge badge-ok' : 'badge badge-muted'}>
                        {u.enabled ? '启用' : '禁用'}
                      </span>
                    </td>
                    <td className="mono">
                      <span className={u.in_flight > 0 ? 'text-emerald' : ''}>{u.in_flight}</span> /{' '}
                      {u.max_concurrency > 0 ? u.max_concurrency : '∞'}
                    </td>
                    <td className="num mono">{u.rpm_limit > 0 ? u.rpm_limit : '∞'}</td>
                    <td style={{ minWidth: 180 }}>
                      <div className="bar-label mono">
                        <span>{u.tokens_used.toLocaleString()}</span>
                        <span className="muted">
                          {u.token_quota > 0 ? `/ ${u.token_quota.toLocaleString()} (${quotaPct}%)` : '不限额'}
                        </span>
                      </div>
                      {u.token_quota > 0 && (
                        <div className="progress-track">
                          <div
                            className={`progress-fill ${quotaPct >= 90 ? 'fill-err' : quotaPct >= 70 ? 'fill-warn' : 'fill-cyan'}`}
                            style={{ width: `${quotaPct}%` }}
                          />
                        </div>
                      )}
                    </td>
                    <td>
                      <div className="tag-list">
                        {u.allowed_models.length === 0 ? (
                          <span className="tag">全部模型</span>
                        ) : (
                          u.allowed_models.map((m) => (
                            <span className="tag mono" key={m}>
                              {m}
                            </span>
                          ))
                        )}
                      </div>
                    </td>
                    <td className="num">
                      <div className="row-actions">
                        <button
                          className="btn-icon"
                          title="轮换虚拟 Key"
                          onClick={() => handleRotate(u)}
                        >
                          <KeyRound size={14} />
                        </button>
                        <button
                          className="btn-icon"
                          title={u.enabled ? '禁用' : '启用'}
                          onClick={() => handleToggle(u)}
                        >
                          <Power size={14} />
                        </button>
                        <button
                          className="btn-icon danger"
                          title="删除"
                          onClick={() => handleDelete(u)}
                        >
                          <Trash2 size={14} />
                        </button>
                      </div>
                    </td>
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
