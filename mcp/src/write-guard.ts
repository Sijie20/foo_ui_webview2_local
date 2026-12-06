import path from "node:path";

import type { CallToolResult } from "@modelcontextprotocol/sdk/types.js";

import {
    formatBridgeFailure,
    type BridgeExecutor,
} from "./bridge-executor.js";
import type { ToolProfile } from "./bridge-tools.js";
import { errorResult, jsonResult } from "./tool-results.js";

/** Bridge write methods wrapped by the deterministic lock-check + status-poll guard. */
export const GUARDED_WRITE_METHODS: ReadonlySet<string> = new Set([
    "metadata.write",
    "metadata.writeBatch",
    "lyrics.save",
]);

/** Supported guarded metadata/lyrics write method names. */
export type GuardedWriteMethod = "metadata.write" | "metadata.writeBatch" | "lyrics.save";

/** Lyrics bridge methods that receive a profile-scoped default for `allowOutsideMediaLibrary`. */
export const LYRICS_PATH_SCOPED_METHODS: ReadonlySet<string> = new Set([
    "lyrics.get",
    "lyrics.exists",
    "lyrics.save",
]);

/** Default interval between `metadata.writeStatus` polls, in milliseconds. */
export const DEFAULT_WRITE_POLL_INTERVAL_MS = 200;

/** Default total polling budget before returning a pending receipt, in milliseconds. */
export const DEFAULT_WRITE_POLL_BUDGET_MS = 8000;

/** One active lock entry returned by `metadata.writeLocks`. */
export interface MetadataWriteLock {
    key?: string;
    path?: string;
    handlePath?: string;
    subsong?: number;
    requestId?: number;
    since?: number;
}

/** Match between a requested write target path and an active host file lock. */
export interface WriteLockConflict {
    path: string;
    holder: MetadataWriteLock;
}

/** Timing, profile, and size options for guarded metadata write execution. */
export interface WriteGuardOptions {
    /** Active MCP tool profile for `allowHydration` default injection (`"user"` -> `false`, `"dev"` -> `true`; defaults to `"user"`). */
    profile?: ToolProfile;
    /** Maximum character count for text results before truncation. */
    maxResponseChars?: number;
    /** Milliseconds between `metadata.writeStatus` polls (default 200). */
    pollIntervalMs?: number;
    /** Maximum milliseconds spent polling `metadata.writeStatus` (default 8000). */
    pollBudgetMs?: number;
    /** Clock source for deterministic testing (default `Date.now`). */
    now?: () => number;
    /** Sleep implementation for deterministic testing (default `setTimeout`). */
    sleep?: (ms: number) => Promise<void>;
}

/** Returns true when `method` must pass through the guarded metadata write sequence. */
export function isGuardedWriteMethod(method: string): method is GuardedWriteMethod {
    return GUARDED_WRITE_METHODS.has(method);
}

/** Returns true when `method` receives a profile-scoped `allowOutsideMediaLibrary` default. */
export function isLyricsPathScopedMethod(method: string): boolean {
    return LYRICS_PATH_SCOPED_METHODS.has(method);
}

/**
 * Resolves the effective `allowHydration` flag sent to the host for a guarded write:
 * an explicit boolean argument always wins; when omitted, `"dev"` defaults to `true`
 * and `"user"` defaults to `false` (fail-closed).
 */
export function resolveAllowHydration(
    params: Record<string, unknown>,
    profile: ToolProfile = "user"
): boolean {
    if (typeof params.allowHydration === "boolean") {
        return params.allowHydration;
    }
    return profile === "dev";
}

/**
 * Resolves the effective `allowOutsideMediaLibrary` flag sent to the host for `lyrics.*`:
 * an explicit boolean argument always wins; when omitted, `"dev"` defaults to `true`
 * and `"user"` defaults to `false` (fail-closed).
 */
export function resolveAllowOutsideMediaLibrary(
    params: Record<string, unknown>,
    profile: ToolProfile = "user"
): boolean {
    if (typeof params.allowOutsideMediaLibrary === "boolean") {
        return params.allowOutsideMediaLibrary;
    }
    return profile === "dev";
}

/**
 * Normalizes a track path for lock comparison by stripping subsong suffixes
 * (`|subsong:N`, trailing `#N`) and `file://` URL prefixes, normalizing Windows
 * separators/segments, and lowercasing.
 */
export function normalizeWriteTargetPath(raw: string): string {
    let cleaned = raw.trim();
    if (!cleaned) return "";

    const pipeIndex = cleaned.indexOf("|subsong:");
    if (pipeIndex !== -1) {
        cleaned = cleaned.slice(0, pipeIndex);
    } else {
        const hashIndex = cleaned.lastIndexOf("#");
        if (hashIndex !== -1 && hashIndex < cleaned.length - 1) {
            const suffix = cleaned.slice(hashIndex + 1);
            if (/^\d+$/.test(suffix)) {
                cleaned = cleaned.slice(0, hashIndex);
            }
        }
    }

    if (/^file:\/\//i.test(cleaned)) {
        cleaned = cleaned.replace(/^file:\/\/\/(?=[a-zA-Z]:)/i, "");
        cleaned = cleaned.replace(/^file:\/\//i, "");
    }

    if (!cleaned) return "";
    return path.win32.normalize(cleaned).toLowerCase();
}

/**
 * Finds target paths that conflict with any currently active write lock.
 */
export function findLockConflicts(
    targetPaths: readonly string[],
    locks: readonly MetadataWriteLock[]
): WriteLockConflict[] {
    if (targetPaths.length === 0 || locks.length === 0) return [];

    const lockedByNormalizedPath = new Map<string, MetadataWriteLock>();
    for (const lock of locks) {
        const candidates: string[] = [];
        if (typeof lock.path === "string") candidates.push(lock.path);
        if (typeof lock.handlePath === "string") candidates.push(lock.handlePath);
        if (typeof lock.key === "string" && lock.key.startsWith("path:")) {
            candidates.push(lock.key.slice("path:".length));
        }
        for (const candidate of candidates) {
            const normalized = normalizeWriteTargetPath(candidate);
            if (normalized && !lockedByNormalizedPath.has(normalized)) {
                lockedByNormalizedPath.set(normalized, lock);
            }
        }
    }

    const conflicts: WriteLockConflict[] = [];
    for (const targetPath of targetPaths) {
        const normalized = normalizeWriteTargetPath(targetPath);
        if (!normalized) continue;
        const holder = lockedByNormalizedPath.get(normalized);
        if (holder) {
            conflicts.push({ path: targetPath, holder });
        }
    }
    return conflicts;
}

/**
 * Wraps `metadata.write`, `metadata.writeBatch`, or `lyrics.save` in a deterministic safety sequence:
 * 1. Inject profile-scoped default for `allowHydration` when omitted (`user` -> `false`, `dev` -> `true`).
 * 2. When `dryRun` is `true`, forward straight to the host for zero-hydration preflight without lock checks or status polling.
 * 3. Check `metadata.writeLocks`; abort with structured `WRITE_LOCKED` error on target conflict.
 * 4. Dispatch the write (subject to host cloud-hydration preflight & pre-dispatch gate) and extract `requestId`.
 * 5. Poll `metadata.writeStatus` every 200ms up to an 8000ms budget.
 * 6. Return a synthesized receipt on terminal phase (`applied` / `rejected` / `cancelled`)
 *    or a `pending` receipt carrying `requestId` when the budget expires (never re-dispatching),
 *    setting `isError: true` for `rejected` and `isError: false` for `applied`, `cancelled`,
 *    and budget-exceeded `pending`.
 */
export function createGuardedWriteHandler(
    bridge: Pick<BridgeExecutor, "call">,
    method: GuardedWriteMethod,
    options: WriteGuardOptions = {}
): (params: Record<string, unknown>) => Promise<CallToolResult> {
    const profile: ToolProfile = options.profile ?? "user";
    const pollIntervalMs = options.pollIntervalMs ?? DEFAULT_WRITE_POLL_INTERVAL_MS;
    const pollBudgetMs = options.pollBudgetMs ?? DEFAULT_WRITE_POLL_BUDGET_MS;
    const now = options.now ?? Date.now;
    const sleep = options.sleep ?? defaultSleep;
    const maxResponseChars = options.maxResponseChars;

    return async (params) => {
        const effectiveParams: Record<string, unknown> = {
            ...params,
            allowHydration: resolveAllowHydration(params, profile),
            ...(isLyricsPathScopedMethod(method)
                ? { allowOutsideMediaLibrary: resolveAllowOutsideMediaLibrary(params, profile) }
                : {}),
        };

        if (effectiveParams.dryRun === true) {
            const preflight = await bridge.call(method, effectiveParams);
            if (!preflight.success) {
                return errorResult(formatBridgeFailure(preflight));
            }
            return jsonResult(preflight.data, maxResponseChars);
        }

        const targetPaths = extractTargetPaths(method, effectiveParams);

        const locksResult = await bridge.call("metadata.writeLocks", {});
        if (!locksResult.success) {
            return errorResult(formatBridgeFailure(locksResult));
        }

        const locks = extractLocks(locksResult.data);
        const conflicts = findLockConflicts(targetPaths, locks);
        if (conflicts.length > 0) {
            if (method === "metadata.write" || method === "lyrics.save") {
                return errorResult(formatBridgeFailure({
                    success: false,
                    error: method === "lyrics.save"
                        ? "Lyrics target file is locked for writing"
                        : "Metadata file is locked for writing",
                    code: "WRITE_LOCKED",
                    details: {
                        path: conflicts[0].path,
                        holder: conflicts[0].holder,
                    },
                }));
            }
            return errorResult(formatBridgeFailure({
                success: false,
                error: "One or more metadata files are locked for writing",
                code: "WRITE_LOCKED",
                details: {
                    busy: conflicts.map(({ path: conflictPath, holder }) => ({
                        path: conflictPath,
                        holder,
                    })),
                },
            }));
        }

        const dispatch = await bridge.call(method, effectiveParams);
        if (!dispatch.success) {
            return errorResult(formatBridgeFailure(dispatch));
        }

        const receipt = isRecord(dispatch.data) ? dispatch.data : undefined;
        const requestId = receipt && typeof receipt.requestId === "number" && Number.isInteger(receipt.requestId)
            ? receipt.requestId
            : undefined;

        if (!receipt || requestId === undefined || isUndispatchedNoOp(method, receipt)) {
            return jsonResult(dispatch.data, maxResponseChars);
        }

        const deadline = now() + pollBudgetMs;
        let lastStatus: Record<string, unknown> = { requestId, phase: "pending" };

        for (;;) {
            const statusResult = await bridge.call("metadata.writeStatus", { requestId });
            if (!statusResult.success) {
                const existingDetails = isRecord(statusResult.details) ? statusResult.details : {};
                return errorResult(formatBridgeFailure({
                    ...statusResult,
                    details: {
                        ...existingDetails,
                        requestId,
                        dispatched: true,
                    },
                }));
            }

            const statusData = isRecord(statusResult.data)
                ? statusResult.data
                : { requestId, phase: "unknown" };
            const phase = typeof statusData.phase === "string" ? statusData.phase : "unknown";
            lastStatus = { ...statusData, requestId, phase };

            if (phase !== "pending") {
                return synthesizedWriteResult(
                    {
                        ...receipt,
                        requestId,
                        writeStatus: lastStatus,
                    },
                    phase === "rejected",
                    maxResponseChars
                );
            }

            const remaining = deadline - now();
            if (remaining <= 0) {
                return synthesizedWriteResult(
                    {
                        ...receipt,
                        requestId,
                        writeStatus: lastStatus,
                    },
                    false,
                    maxResponseChars
                );
            }

            await sleep(Math.min(pollIntervalMs, remaining));
        }
    };
}

function targetsExternalLyricsFile(params: Record<string, unknown>): boolean {
    if (!Array.isArray(params.target)) return true;
    return params.target.some((entry) => entry === "file" || entry === "all");
}

function extractTargetPaths(method: GuardedWriteMethod, params: Record<string, unknown>): string[] {
    if (method === "metadata.write") {
        return typeof params.path === "string" ? [params.path] : [];
    }
    if (method === "lyrics.save") {
        const paths: string[] = [];
        if (typeof params.path === "string" && params.path.trim().length > 0) {
            paths.push(params.path);
            if (
                targetsExternalLyricsFile(params) &&
                typeof params.filename === "string" &&
                params.filename.length > 0 &&
                !/[\\/:]/.test(params.filename)
            ) {
                const normalizedAudio = normalizeWriteTargetPath(params.path);
                const dir = normalizedAudio ? path.win32.dirname(normalizedAudio) : "";
                if (dir && dir !== "." && dir !== normalizedAudio) {
                    paths.push(path.win32.join(dir, params.filename));
                }
            }
        }
        return paths;
    }
    if (!Array.isArray(params.items)) return [];
    const paths: string[] = [];
    for (const item of params.items) {
        if (isRecord(item) && typeof item.path === "string") {
            paths.push(item.path);
        }
    }
    return paths;
}

function extractLocks(data: unknown): MetadataWriteLock[] {
    if (!isRecord(data) || !Array.isArray(data.locks)) return [];
    return data.locks.filter(isRecord) as MetadataWriteLock[];
}

function isUndispatchedNoOp(method: GuardedWriteMethod, receipt: Record<string, unknown>): boolean {
    if (receipt.dryRun === true) return true;
    if (method === "metadata.write") {
        if (receipt.dispatched === false) return true;
        if (receipt.dispatched !== true && receipt.note === "No tags to update") return true;
        return false;
    }
    if (method === "lyrics.save") {
        return receipt.dispatched === false;
    }
    return receipt.successCount === 0;
}

function synthesizedWriteResult(
    payload: Record<string, unknown>,
    isError: boolean,
    maxResponseChars?: number
): CallToolResult {
    return {
        ...jsonResult(payload, maxResponseChars),
        isError,
    };
}

function isRecord(value: unknown): value is Record<string, unknown> {
    return value !== null && typeof value === "object" && !Array.isArray(value);
}

function defaultSleep(ms: number): Promise<void> {
    return new Promise((resolve) => setTimeout(resolve, ms));
}
