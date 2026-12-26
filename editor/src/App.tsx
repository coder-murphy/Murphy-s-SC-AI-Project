import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import {
  AlertTriangle,
  CheckCircle2,
  Code2,
  Columns2,
  Cpu,
  Download,
  FilePlus2,
  FolderOpen,
  GitBranch,
  Hammer,
  Redo2,
  Save,
  Undo2,
  Upload,
  Zap,
} from 'lucide-react';
import defaultPlanRaw from '@plans/coop_terran.json';
import { BlockNodeCard } from './components/BlockNodeCard';
import { JsonPane } from './components/JsonPane';
import { ProfileSidebar, type TelemetryData } from './components/ProfileSidebar';
import { createBlankPlan } from './model/catalog';
import type { GenericNode, Plan, PlanListItem, Profile, WeightId } from './model/types';
import { validatePlan } from './model/validator';

type ViewMode = 'decision' | 'production' | 'split' | 'json';

interface ToastState {
  kind: 'ok' | 'err' | 'info';
  text: string;
}

const MAX_HISTORY = 60;

function deepClone<T>(v: T): T {
  return JSON.parse(JSON.stringify(v));
}

export function App() {
  const [plan, setPlan] = useState<Plan>(() => deepClone(defaultPlanRaw as unknown as Plan));
  const [historyPast, setHistoryPast] = useState<Plan[]>([]);
  const [historyFuture, setHistoryFuture] = useState<Plan[]>([]);

  const [viewMode, setViewMode] = useState<ViewMode>('split');
  const [highlightedWeight, setHighlightedWeight] = useState<WeightId | null>(null);
  const [showIssues, setShowIssues] = useState(false);

  const [localApiOnline, setLocalApiOnline] = useState(false);
  const [planList, setPlanList] = useState<PlanListItem[]>([]);
  const [clientDir, setClientDir] = useState('');
  const [telemetry, setTelemetry] = useState<TelemetryData | null>(null);

  const [toast, setToast] = useState<ToastState | null>(null);
  const fileInputRef = useRef<HTMLInputElement>(null);

  const flash = useCallback((kind: ToastState['kind'], text: string) => {
    setToast({ kind, text });
  }, []);

  useEffect(() => {
    if (!toast) return;
    const t = setTimeout(() => setToast(null), 3800);
    return () => clearTimeout(t);
  }, [toast]);

  // Commit a plan change with undo history
  const updatePlan = useCallback((updater: (prev: Plan) => Plan) => {
    setPlan((prev) => {
      const next = updater(prev);
      if (next === prev) return prev;
      setHistoryPast((past) => [...past.slice(-(MAX_HISTORY - 1)), prev]);
      setHistoryFuture([]);
      return next;
    });
  }, []);

  const undo = useCallback(() => {
    setHistoryPast((past) => {
      if (past.length === 0) return past;
      const previous = past[past.length - 1];
      setPlan((curr) => {
        setHistoryFuture((f) => [curr, ...f.slice(0, MAX_HISTORY - 1)]);
        return previous;
      });
      return past.slice(0, -1);
    });
  }, []);

  const redo = useCallback(() => {
    setHistoryFuture((future) => {
      if (future.length === 0) return future;
      const next = future[0];
      setPlan((curr) => {
        setHistoryPast((p) => [...p.slice(-(MAX_HISTORY - 1)), curr]);
        return next;
      });
      return future.slice(1);
    });
  }, []);

  // Keyboard shortcuts: Ctrl+Z / Ctrl+Y / Ctrl+Shift+Z
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if ((e.ctrlKey || e.metaKey) && !e.altKey) {
        if (e.key.toLowerCase() === 'z' && !e.shiftKey) {
          if (document.activeElement?.tagName === 'TEXTAREA' || document.activeElement?.tagName === 'INPUT') {
            return;
          }
          e.preventDefault();
          undo();
        } else if (e.key.toLowerCase() === 'y' || (e.key.toLowerCase() === 'z' && e.shiftKey)) {
          if (document.activeElement?.tagName === 'TEXTAREA' || document.activeElement?.tagName === 'INPUT') {
            return;
          }
          e.preventDefault();
          redo();
        }
      }
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [undo, redo]);

  // Probe local Vite file API & load plans/config
  const refreshPlanList = useCallback(async () => {
    try {
      const res = await fetch('/api/plans');
      if (!res.ok) return false;
      const data = (await res.json()) as { plans?: PlanListItem[] };
      setLocalApiOnline(true);
      setPlanList(data.plans || []);
      return true;
    } catch {
      setLocalApiOnline(false);
      return false;
    }
  }, []);

  useEffect(() => {
    (async () => {
      const ok = await refreshPlanList();
      if (!ok) return;
      try {
        const cfgRes = await fetch('/api/config');
        if (cfgRes.ok) {
          const cfg = (await cfgRes.json()) as { clientDir?: string };
          if (cfg.clientDir) setClientDir(cfg.clientDir);
        }
      } catch {
        // non-fatal
      }
    })();
  }, [refreshPlanList]);

  // Poll live telemetry from StarCraft bwapi-data/write/state.json when local API is online
  useEffect(() => {
    if (!localApiOnline || !clientDir.trim()) {
      setTelemetry(null);
      return;
    }
    let alive = true;
    const poll = async () => {
      try {
        const res = await fetch('/api/telemetry');
        if (res.ok && alive) {
          setTelemetry(await res.json());
        }
      } catch {
        // ignore transient errors
      }
    };
    poll();
    const timer = setInterval(poll, 4000);
    return () => {
      alive = false;
      clearInterval(timer);
    };
  }, [localApiOnline, clientDir]);

  // Live Ajv + semantic validation
  const issues = useMemo(() => validatePlan(plan), [plan]);
  const errorCount = useMemo(() => issues.filter((i) => i.severity === 'error').length, [issues]);
  const warningCount = useMemo(() => issues.filter((i) => i.severity === 'warning').length, [issues]);
  const errorPaths = useMemo(
    () => new Set(issues.filter((i) => i.severity === 'error').map((i) => i.path)),
    [issues]
  );

  // Local API actions
  const loadRepoPlan = async (name: string) => {
    try {
      const res = await fetch(`/api/plans/${encodeURIComponent(name)}`);
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || '加载失败');
      setPlan(data.plan as Plan);
      setHistoryPast([]);
      setHistoryFuture([]);
      flash('info', `已加载 plans/${name}.json`);
    } catch (e) {
      flash('err', e instanceof Error ? e.message : String(e));
    }
  };

  const saveClientDir = async () => {
    if (!localApiOnline) return;
    try {
      await fetch('/api/config', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ clientDir }),
      });
    } catch {
      // ignore
    }
  };

  const saveToRepo = async () => {
    if (errorCount > 0) {
      setShowIssues(true);
      flash('err', `存在 ${errorCount} 处 Schema 错误，请先修复再保存`);
      return;
    }
    const name = plan.meta.name.trim();
    if (!name) {
      flash('err', '请填写方案文件名 ID（meta.name）');
      return;
    }
    try {
      const res = await fetch(`/api/plans/${encodeURIComponent(name)}`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ plan }),
      });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || '保存失败');
      await refreshPlanList();
      flash('ok', `已原子保存到 plans/${name}.json`);
    } catch (e) {
      flash('err', e instanceof Error ? e.message : String(e));
    }
  };

  const hotDeployToClient = async () => {
    if (errorCount > 0) {
      setShowIssues(true);
      flash('err', `存在 ${errorCount} 处 Schema 错误，已拦截热部署`);
      return;
    }
    const name = plan.meta.name.trim();
    if (!name) {
      flash('err', '请填写方案文件名 ID（meta.name）');
      return;
    }
    if (!clientDir.trim()) {
      flash('err', '请先在左下角填写 StarCraft 客户端目录');
      return;
    }
    await saveClientDir();
    try {
      const res = await fetch('/api/deploy', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ clientDir, name, plan }),
      });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || '部署失败');
      flash('ok', `已原子写入客户端 plans/${name}.json（对局内将自动热重载）`);
    } catch (e) {
      flash('err', e instanceof Error ? e.message : String(e));
    }
  };

  const handleExportDownload = () => {
    const name = plan.meta.name.trim() || 'sc_ai_plan';
    const blob = new Blob([JSON.stringify(plan, null, 2) + '\n'], { type: 'application/json' });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = `${name}.json`;
    a.click();
    URL.revokeObjectURL(url);
    flash('info', `已导出 ${name}.json`);
  };

  const handleImportFile = (file: File) => {
    const reader = new FileReader();
    reader.onload = () => {
      try {
        const parsed = JSON.parse(String(reader.result || '')) as Plan;
        if (!parsed || typeof parsed !== 'object' || !parsed.meta || !parsed.profile) {
          throw new Error('文件缺少 meta / profile / decision / production 结构');
        }
        updatePlan(() => parsed);
        flash('ok', `已导入 ${file.name}`);
      } catch (e) {
        flash('err', `导入失败：${e instanceof Error ? e.message : String(e)}`);
      }
    };
    reader.readAsText(file, 'utf-8');
  };

  const handleNewPlan = () => {
    const name = window.prompt('输入新方案文件名 ID（英文/数字/下划线，如 mech_terran）：', 'custom_terran');
    if (!name) return;
    const clean = name.trim().replace(/[^a-zA-Z0-9_-]/g, '_');
    if (!clean) return;
    updatePlan(() => createBlankPlan(clean));
    flash('info', `已创建空白方案 ${clean}`);
  };

  return (
    <div className="app-shell">
      {/* Top Bar */}
      <header className="topbar">
        <div className="topbar-left">
          <div className="brand">
            <Cpu size={20} className="brand-icon" />
            <div>
              <div className="brand-title">SC AI · 积木编辑器</div>
              <div className="brand-sub">契约 v1 · Ajv 2020-12 实时校验</div>
            </div>
          </div>

          <div className="divider-v" />

          {localApiOnline && planList.length > 0 && (
            <div className="plan-picker">
              <FolderOpen size={14} />
              <select
                className="input-select top-select"
                value={planList.some((p) => p.name === plan.meta.name) ? plan.meta.name : ''}
                onChange={(e) => {
                  if (e.target.value) loadRepoPlan(e.target.value);
                }}
              >
                {!planList.some((p) => p.name === plan.meta.name) && (
                  <option value="">（未保存：{plan.meta.name}）</option>
                )}
                {planList.map((p) => (
                  <option key={p.name} value={p.name}>
                    {p.name}.json · {p.title}
                  </option>
                ))}
              </select>
            </div>
          )}

          <button type="button" className="btn-secondary btn-sm" onClick={handleNewPlan}>
            <FilePlus2 size={14} /> 新建
          </button>

          <button
            type="button"
            className="icon-btn"
            disabled={historyPast.length === 0}
            title="撤销 (Ctrl+Z)"
            onClick={undo}
          >
            <Undo2 size={15} />
          </button>
          <button
            type="button"
            className="icon-btn"
            disabled={historyFuture.length === 0}
            title="重做 (Ctrl+Y)"
            onClick={redo}
          >
            <Redo2 size={15} />
          </button>
        </div>

        {/* Center view switcher */}
        <div className="view-tabs">
          <button
            type="button"
            className={`view-tab ${viewMode === 'split' ? 'active' : ''}`}
            onClick={() => setViewMode('split')}
          >
            <Columns2 size={14} /> 双树并排
          </button>
          <button
            type="button"
            className={`view-tab ${viewMode === 'decision' ? 'active' : ''}`}
            onClick={() => setViewMode('decision')}
          >
            <GitBranch size={14} /> 决策树
          </button>
          <button
            type="button"
            className={`view-tab ${viewMode === 'production' ? 'active' : ''}`}
            onClick={() => setViewMode('production')}
          >
            <Hammer size={14} /> 生产树
          </button>
          <button
            type="button"
            className={`view-tab ${viewMode === 'json' ? 'active' : ''}`}
            onClick={() => setViewMode('json')}
          >
            <Code2 size={14} /> JSON
          </button>
        </div>

        {/* Right actions */}
        <div className="topbar-right">
          <button
            type="button"
            className={`status-pill ${errorCount > 0 ? 'status-err' : warningCount > 0 ? 'status-warn' : 'status-ok'}`}
            onClick={() => setShowIssues((v) => !v)}
            title="点击展开/收起校验详情"
          >
            {errorCount > 0 ? (
              <>
                <AlertTriangle size={14} /> {errorCount} 错误
              </>
            ) : warningCount > 0 ? (
              <>
                <AlertTriangle size={14} /> 通过 ({warningCount} 提示)
              </>
            ) : (
              <>
                <CheckCircle2 size={14} /> Schema 通过
              </>
            )}
          </button>

          <input
            ref={fileInputRef}
            type="file"
            accept=".json,application/json"
            style={{ display: 'none' }}
            onChange={(e) => {
              const f = e.target.files?.[0];
              if (f) handleImportFile(f);
              e.target.value = '';
            }}
          />
          <button
            type="button"
            className="btn-secondary btn-sm"
            title="从本地导入 Plan JSON"
            onClick={() => fileInputRef.current?.click()}
          >
            <Upload size={14} /> 导入
          </button>
          <button
            type="button"
            className="btn-secondary btn-sm"
            title="导出为 JSON 文件"
            onClick={handleExportDownload}
          >
            <Download size={14} /> 导出
          </button>

          {localApiOnline && (
            <>
              <button
                type="button"
                className="btn-secondary btn-sm"
                title="原子保存到仓库 plans/*.json"
                onClick={saveToRepo}
              >
                <Save size={14} /> 保存仓库
              </button>
              <button
                type="button"
                className="btn-primary btn-sm"
                title="原子写入游戏客户端 bwapi-data/AI/plans/，触发对局内热重载"
                onClick={hotDeployToClient}
              >
                <Zap size={14} /> 热更新到游戏
              </button>
            </>
          )}
        </div>
      </header>

      {/* Toast */}
      {toast && <div className={`toast toast-${toast.kind}`}>{toast.text}</div>}

      {/* Main Content */}
      <div className="workspace">
        <ProfileSidebar
          plan={plan}
          clientDir={clientDir}
          highlightedWeight={highlightedWeight}
          telemetry={telemetry}
          localApiOnline={localApiOnline}
          onChangeMeta={(patch) =>
            updatePlan((p) => ({
              ...p,
              meta: { ...p.meta, ...patch },
            }))
          }
          onChangeProfile={(nextProfile: Profile) =>
            updatePlan((p) => ({
              ...p,
              profile: nextProfile,
            }))
          }
          onHighlightWeight={setHighlightedWeight}
          onChangeClientDir={setClientDir}
          onSaveClientDir={saveClientDir}
        />

        <main className="canvas-area">
          {viewMode === 'json' ? (
            <JsonPane
              plan={plan}
              onApply={(next) => {
                updatePlan(() => next);
                flash('ok', '已从 JSON 源码同步到积木树');
              }}
            />
          ) : (
            <div className={`trees-grid ${viewMode === 'split' ? 'trees-split' : 'trees-single'}`}>
              {(viewMode === 'split' || viewMode === 'decision') && (
                <section className="tree-panel">
                  <div className="tree-panel-head">
                    <div className="tree-panel-title">
                      <GitBranch size={16} className="tree-icon-dec" />
                      <span>决策树 (decision)</span>
                    </div>
                    <span className="tree-panel-sub">
                      自上而下判断模式 (mode) 与军事意图 (order)，第一条命中即止
                    </span>
                  </div>
                  <div className="tree-scroll">
                    <BlockNodeCard
                      isRoot
                      node={plan.decision}
                      context="decision"
                      profile={plan.profile}
                      race={plan.meta.race}
                      path="/decision"
                      errorPaths={errorPaths}
                      highlightedWeight={highlightedWeight}
                      onChange={(next: GenericNode) =>
                        updatePlan((p) => ({ ...p, decision: next }))
                      }
                    />
                  </div>
                </section>
              )}

              {(viewMode === 'split' || viewMode === 'production') && (
                <section className="tree-panel">
                  <div className="tree-panel-head">
                    <div className="tree-panel-title">
                      <Hammer size={16} className="tree-icon-prod" />
                      <span>生产树 (production)</span>
                    </div>
                    <span className="tree-panel-sub">
                      按 5 条独立通道（训练 / 建筑 / 扩张 / 科技 / 采气）并行落地首个未满足需求
                    </span>
                  </div>
                  <div className="tree-scroll">
                    <BlockNodeCard
                      isRoot
                      node={plan.production}
                      context="production"
                      profile={plan.profile}
                      race={plan.meta.race}
                      path="/production"
                      errorPaths={errorPaths}
                      highlightedWeight={highlightedWeight}
                      onChange={(next: GenericNode) =>
                        updatePlan((p) => ({ ...p, production: next }))
                      }
                    />
                  </div>
                </section>
              )}
            </div>
          )}

          {/* Validation drawer */}
          {showIssues && (
            <div className="issues-drawer">
              <div className="issues-head">
                <span>
                  校验面板（{errorCount} 错误 · {warningCount} 提示）
                </span>
                <button type="button" className="icon-btn-xs" onClick={() => setShowIssues(false)}>
                  ×
                </button>
              </div>
              {issues.length === 0 ? (
                <div className="issues-empty">一切完美！完全符合 contract/plan.schema.json。</div>
              ) : (
                <ul className="issues-list">
                  {issues.map((item, idx) => (
                    <li key={idx} className={`issue-row issue-${item.severity}`}>
                      <span className="issue-badge">
                        {item.severity === 'error' ? '错误' : '提示'}
                      </span>
                      <code className="issue-path">{item.path}</code>
                      <span className="issue-msg">{item.message}</span>
                    </li>
                  ))}
                </ul>
              )}
            </div>
          )}
        </main>
      </div>
    </div>
  );
}

export default App;
