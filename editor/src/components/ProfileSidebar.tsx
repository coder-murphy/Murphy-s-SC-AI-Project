import { Sliders, FolderSync, Radio, Sparkles, Trophy } from 'lucide-react';
import { catalog } from '../model/catalog';
import type { Plan, Profile, RecentMatch, WeightId } from '../model/types';

export interface TelemetryData {
  available: boolean;
  clientDir?: string;
  recentMatches?: RecentMatch[] | null;
  state?: {
    seconds?: number;
    minerals?: number;
    gas?: number;
    supplyUsed?: number;
    supplyTotal?: number;
    mode?: string;
    order?: string;
    workers?: number;
    armySupply?: number;
  };
  errorsTail?: string[];
}

interface ProfileSidebarProps {
  plan: Plan;
  clientDir: string;
  highlightedWeight: WeightId | null;
  telemetry: TelemetryData | null;
  localApiOnline: boolean;
  onChangeMeta: (patch: Partial<Plan['meta']>) => void;
  onChangeProfile: (next: Profile) => void;
  onHighlightWeight: (w: WeightId | null) => void;
  onChangeClientDir: (dir: string) => void;
  onSaveClientDir: () => void;
}

export function ProfileSidebar({
  plan,
  clientDir,
  highlightedWeight,
  telemetry,
  localApiOnline,
  onChangeMeta,
  onChangeProfile,
  onHighlightWeight,
  onChangeClientDir,
  onSaveClientDir,
}: ProfileSidebarProps) {
  const matches = telemetry?.clientDir === clientDir.trim() ? telemetry?.recentMatches : undefined;
  const wins = matches?.filter((match) => match.winner).length ?? 0;
  const applyPreset = (presetKey: string) => {
    const preset = catalog.presets[presetKey];
    if (!preset) return;
    onChangeProfile({ ...preset.weights });
  };

  return (
    <aside className="sidebar">
      {/* Meta */}
      <section className="side-card">
        <div className="side-card-title">
          方案信息 (Meta)
          <a className="preset-pill match-link" href="#recent-matches">
            <Trophy size={12} /> 近期战绩
          </a>
        </div>
        <div className="meta-grid">
          <label className="field">
            <span>文件名 ID</span>
            <input
              type="text"
              className="input-text"
              value={plan.meta.name}
              onChange={(e) => onChangeMeta({ name: e.target.value })}
              placeholder="coop_terran"
            />
          </label>
          <label className="field">
            <span>种族</span>
            <select
              className="input-select"
              value={plan.meta.race || 'Terran'}
              onChange={(e) => onChangeMeta({ race: e.target.value })}
            >
              <option value="Terran">Terran (人族)</option>
              <option value="Protoss">Protoss (神族)</option>
              <option value="Zerg">Zerg (虫族)</option>
            </select>
          </label>
          <label className="field field-full">
            <span>展示标题</span>
            <input
              type="text"
              className="input-text"
              value={plan.meta.title || ''}
              onChange={(e) => onChangeMeta({ title: e.target.value })}
              placeholder="人族合作助手"
            />
          </label>
          <label className="field field-full">
            <span>说明</span>
            <textarea
              className="input-textarea"
              rows={2}
              value={plan.meta.description || ''}
              onChange={(e) => onChangeMeta({ description: e.target.value })}
            />
          </label>
          <label className="field">
            <span>评估周期 (帧)</span>
            <input
              type="number"
              className="input-num"
              min={1}
              max={240}
              value={plan.meta.evalEveryFrames ?? 12}
              onChange={(e) => {
                const v = Math.max(1, Math.min(240, Number(e.target.value) || 12));
                onChangeMeta({ evalEveryFrames: v });
              }}
            />
          </label>
          <label className="field">
            <span>版本</span>
            <input
              type="number"
              className="input-num"
              min={1}
              value={plan.meta.version ?? 1}
              onChange={(e) => onChangeMeta({ version: Math.max(1, Number(e.target.value) || 1) })}
            />
          </label>
        </div>
      </section>

      {/* Profile Weights */}
      <section className="side-card">
        <div className="side-card-head">
          <span className="side-card-title">
            <Sliders size={14} /> 发育权重 (Profile)
          </span>
        </div>

        <div className="preset-row">
          {Object.entries(catalog.presets).map(([key, preset]) => (
            <button
              key={key}
              type="button"
              className="preset-pill"
              onClick={() => applyPreset(key)}
              title={`一键应用「${preset.title}」预设权重`}
            >
              <Sparkles size={11} />
              {preset.title}
            </button>
          ))}
        </div>

        <div className="weight-list">
          {catalog.weights.map((w) => {
            const val = plan.profile[w.id] ?? w.default;
            const active = highlightedWeight === w.id;
            return (
              <div
                key={w.id}
                className={`weight-item ${active ? 'weight-item-active' : ''}`}
                onMouseEnter={() => onHighlightWeight(w.id)}
                onMouseLeave={() => onHighlightWeight(null)}
              >
                <div className="weight-header">
                  <span className="weight-name" title={w.description}>
                    {w.title}
                  </span>
                  <span className="weight-val">{val}</span>
                </div>
                <input
                  type="range"
                  min={0}
                  max={100}
                  step={1}
                  value={val}
                  className="weight-slider"
                  onChange={(e) =>
                    onChangeProfile({
                      ...plan.profile,
                      [w.id]: Number(e.target.value),
                    })
                  }
                />
                <div className="weight-desc">{w.description}</div>
              </div>
            );
          })}
        </div>
      </section>

      {/* Hot-reload deploy config */}
      <section className="side-card">
        <div className="side-card-title">
          <FolderSync size={14} /> 游戏热更目录
        </div>
        {!localApiOnline ? (
          <div className="side-hint">
            静态预览模式：请使用顶部「导出 JSON」手动覆盖 <code>bwapi-data/AI/plans/</code>。
          </div>
        ) : (
          <>
            <div className="client-dir-row">
              <input
                type="text"
                className="input-text"
                value={clientDir}
                placeholder="StarCraft 1.16.1 客户端目录（含 bwapi-data）"
                onChange={(e) => onChangeClientDir(e.target.value)}
                onBlur={onSaveClientDir}
              />
            </div>
            <div className="side-hint">
              点击顶部「热更新到游戏」会按契约 §5.5 先写 <code>.tmp</code> 再原子重命名，对局内秒生效。
            </div>
          </>
        )}

        {telemetry?.available && telemetry.state && (
          <div className="telemetry-box">
            <div className="telemetry-head">
              <Radio size={12} className="pulse-dot" /> 实时对局遥测 ({telemetry.state.seconds ?? 0}s)
            </div>
            <div className="telemetry-grid">
              <span>矿 {telemetry.state.minerals ?? 0}</span>
              <span>气 {telemetry.state.gas ?? 0}</span>
              <span>
                人口 {telemetry.state.supplyUsed ?? 0}/{telemetry.state.supplyTotal ?? 0}
              </span>
              <span>农民 {telemetry.state.workers ?? 0}</span>
              <span>模式 {telemetry.state.mode || '?'}</span>
              <span>指令 {telemetry.state.order || 'none'}</span>
            </div>
            {telemetry.errorsTail && telemetry.errorsTail.length > 0 && (
              <div className="telemetry-err">
                plan-errors.log: {telemetry.errorsTail[telemetry.errorsTail.length - 1]}
              </div>
            )}
          </div>
        )}
      </section>
      <section id="recent-matches" className="side-card" aria-label="近期战绩">
        <div className="side-card-title">
          <Trophy size={14} /> 近期战绩 · AI 视角
          {matches && matches.length > 0 && (
            <span className="match-summary">近 {matches.length} 局　{wins} 胜 {matches.length - wins} 负</span>
          )}
        </div>
        {!localApiOnline || !clientDir.trim() ? (
          <div className="side-hint">使用本地编辑器并绑定游戏目录后可查看战绩。</div>
        ) : matches === undefined ? (
          <div className="side-hint">等待读取客户端战绩…</div>
        ) : matches === null ? (
          <div className="side-hint">暂时无法读取战绩，将自动重试。</div>
        ) : matches.length === 0 ? (
          <div className="side-hint">暂无记录。新版 AI 完成对局后会自动更新，旧版对局不会补录。</div>
        ) : (
          matches.map((match, i) => (
            <div key={`${match.timestamp}-${i}`} className="match-row" title={`${match.timestamp}　${match.map}`}>
              <strong className={match.winner ? 'match-win' : 'match-loss'}>{match.winner ? '胜' : '负'}</strong>
              <span>{[match.matchup, match.map].filter(Boolean).join(' · ')}</span>
              <time>{match.timestamp.slice(5, 16)}</time>
            </div>
          ))
        )}
        <div className="side-hint">完整统计见桌面配置器右上角「战绩胜负表」。</div>
      </section>
    </aside>
  );
}
