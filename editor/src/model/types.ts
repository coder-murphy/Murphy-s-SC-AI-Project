export type WeightId =
  | 'economy'
  | 'expansion'
  | 'tech'
  | 'army'
  | 'aggression'
  | 'defense'
  | 'support';

export type PlanMode = 'develop' | 'defend' | 'assist' | 'attack' | 'retreat';
export type OrderKind = 'none' | 'attack' | 'defend' | 'assist' | 'follow' | 'retreat' | 'scout';
export type OrderTarget = 'selfBase' | 'allyBase' | 'enemyBase' | 'nearestEnemyBase' | 'player';
export type BlockCategory = 'cond' | 'order' | 'prod' | 'ctrl';
export type TreeContext = 'decision' | 'production';

export interface WeightExpr {
  weight: WeightId;
  min: number;
  max: number;
}

export type Expr = number | WeightExpr;
export type Scalar = number | string | boolean;

export interface PlanMeta {
  name: string;
  title?: string;
  description?: string;
  version: number;
  race?: string;
  evalEveryFrames?: number;
}

export type Profile = Record<WeightId, number>;

export interface GenericNode {
  type: string;
  [key: string]: unknown;
}

export interface Plan {
  $schema?: string;
  meta: PlanMeta;
  profile: Profile;
  decision: GenericNode;
  production: GenericNode;
}

export interface WeightDef {
  id: WeightId;
  title: string;
  default: number;
  description: string;
}

export interface PresetDef {
  title: string;
  weights: Profile;
}

export interface OptionDef {
  id: string;
  title: string;
}

export interface BlockParamDef {
  name: string;
  label: string;
  type:
    | 'expr'
    | 'number'
    | 'string'
    | 'boolean'
    | 'scalar'
    | 'enum'
    | 'unitType'
    | 'techId'
    | 'cond'
    | 'cond[]'
    | 'node[]';
  required?: boolean;
  default?: unknown;
  min?: number;
  max?: number;
  unit?: string;
  example?: string;
  description?: string;
  options?: Array<string | number>;
}

export interface BlockDef {
  id: string;
  category: BlockCategory;
  title: string;
  summary: string;
  contexts?: TreeContext[];
  params: BlockParamDef[];
}

export interface BlocksCatalog {
  schemaVersion: number;
  contractVersion: number;
  description: string;
  weights: WeightDef[];
  presets: Record<string, PresetDef>;
  modes: OptionDef[];
  orderKinds: OptionDef[];
  orderTargets: OptionDef[];
  blocks: BlockDef[];
}

export interface ValidationIssue {
  severity: 'error' | 'warning';
  path: string;
  message: string;
}

export interface PlanListItem {
  name: string;
  file: string;
  title: string;
  race: string;
}

export interface RecentMatch {
  timestamp: string;
  winner: boolean;
  map: string;
  matchup: string;
}
