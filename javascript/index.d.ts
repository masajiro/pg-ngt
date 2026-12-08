import type { ClientBase } from 'pg';

export { toSql } from 'pgvector';
export declare const version: string;
export declare class ServerExtensionNotInstalled extends Error {
  constructor(message: string);
}

/** A string is one identifier (dots are literal); use a pair for qualification. */
export type RelationName = string | readonly [schema: string, name: string];

export interface IndexOptions {
  table: RelationName;
  column: string;
  /** Unqualified index name; PostgreSQL places it in the table schema. */
  name: string;
  edges?: number;
  /** vector_l2_ops (default), vector_cosine_ops or vector_l1_ops. */
  opClass?: 'vector_l2_ops' | 'vector_cosine_ops' | 'vector_l1_ops';
  ifNotExists?: boolean;
}

/** JSONB follows node-postgres's type parser, including JS number precision. */
export interface SnapshotInfo {
  generation: number;
  live_objects: number;
  max_id: number;
  directory: string;
}

export interface GCStats {
  keys_removed: number;
  versions_removed: number;
  temporary_files_removed: number;
  databases_removed: number;
  skipped: number;
  errors: number;
}

/** Helpers require a connected Client or checked-out PoolClient, not a Pool. */
export declare function registerTypes(client: ClientBase): Promise<void>;
/** CREATE EXTENSION only; server files must already exist. Never upgrades. */
export declare function createExtensions(client: ClientBase): Promise<void>;
export declare function createIndex(client: ClientBase, options: IndexOptions): Promise<void>;
/** File effects cannot be undone by SQL ROLLBACK. */
export declare function publishSnapshot(client: ClientBase, index: RelationName): Promise<SnapshotInfo>;
export declare function dropSnapshot(client: ClientBase, index: RelationName): Promise<number>;
export declare function gcSnapshots(client: ClientBase): Promise<GCStats>;
export declare function cacheStats(client: ClientBase): Promise<Record<string, unknown>>;
export declare function clearCache(client: ClientBase): Promise<void>;

declare const api: Readonly<{
  version: typeof version;
  ServerExtensionNotInstalled: typeof ServerExtensionNotInstalled;
  registerTypes: typeof registerTypes;
  toSql: typeof import('pgvector').toSql;
  createExtensions: typeof createExtensions;
  createIndex: typeof createIndex;
  publishSnapshot: typeof publishSnapshot;
  dropSnapshot: typeof dropSnapshot;
  gcSnapshots: typeof gcSnapshots;
  cacheStats: typeof cacheStats;
  clearCache: typeof clearCache;
}>;
export default api;
