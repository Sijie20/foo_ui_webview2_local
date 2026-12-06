import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { InMemoryTransport } from "@modelcontextprotocol/sdk/inMemory.js";
import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import type { CallToolResult } from "@modelcontextprotocol/sdk/types.js";
import { describe, expect, it, vi } from "vitest";

import type { BridgeResult } from "../src/bridge-executor.js";
import {
    guardBridgeTransport,
    registerBridgeTools,
    type ToolProfile,
} from "../src/bridge-tools.js";
import { bridgeTools } from "../src/generated/bridge-tools.js";
import {
    createGuardedWriteHandler,
    DEFAULT_WRITE_POLL_BUDGET_MS,
    DEFAULT_WRITE_POLL_INTERVAL_MS,
    findLockConflicts,
    GUARDED_WRITE_METHODS,
    isGuardedWriteMethod,
    isLyricsPathScopedMethod,
    LYRICS_PATH_SCOPED_METHODS,
    normalizeWriteTargetPath,
    resolveAllowHydration,
    resolveAllowOutsideMediaLibrary,
    type WriteGuardOptions,
} from "../src/write-guard.js";

function createFakeClock() {
    let current = 0;
    const sleeps: number[] = [];
    return {
        now: () => current,
        sleep: async (ms: number) => {
            sleeps.push(ms);
            current += ms;
        },
        sleeps,
        elapsed: () => current,
    };
}

function resultText(result: CallToolResult | Awaited<ReturnType<Client["callTool"]>>): string {
    return ((result.content ?? []) as Array<{ type: string; text?: string }>)
        .map((c) => c.text ?? "")
        .join("\n");
}

async function createTrackWriteHarness(
    callImpl: (method: string, params?: Record<string, unknown>) => Promise<BridgeResult>,
    options: { profile?: ToolProfile; maxResponseChars?: number; writeGuard?: WriteGuardOptions } = {}
) {
    const server = new McpServer({ name: "write-guard-test-server", version: "1.0.0" });
    const client = new Client(
        { name: "write-guard-test-client", version: "1.0.0" },
        { capabilities: {} }
    );
    const call = vi.fn(callImpl);
    registerBridgeTools(server, { call }, bridgeTools, options);
    const [clientTransport, serverTransport] = InMemoryTransport.createLinkedPair();
    await server.connect(guardBridgeTransport(serverTransport));
    await client.connect(clientTransport);
    return {
        client,
        call,
        async close() {
            await client.close();
            await server.close();
        },
    };
}

describe("write-guard path normalization & lock matching", () => {
    it("normalizes slashes, casing, file:// prefixes, and subsong suffixes consistently", () => {
        expect(normalizeWriteTargetPath("D:/Music/Album/01.flac")).toBe("d:\\music\\album\\01.flac");
        expect(normalizeWriteTargetPath("file://D:\\Music\\Album\\01.flac")).toBe("d:\\music\\album\\01.flac");
        expect(normalizeWriteTargetPath("file:///D:/Music/Album/01.flac")).toBe("d:\\music\\album\\01.flac");
        expect(normalizeWriteTargetPath("D:\\Music\\disc.cue|subsong:2")).toBe("d:\\music\\disc.cue");
        expect(normalizeWriteTargetPath("D:\\Music\\disc.cue#2")).toBe("d:\\music\\disc.cue");
        expect(normalizeWriteTargetPath("D:\\Music\\Track #1.flac")).toBe("d:\\music\\track #1.flac");
    });

    it("matches active locks via path, handlePath, or path:-prefixed key", () => {
        const holder = {
            key: "path:d:\\music\\locked.flac",
            path: "D:\\Music\\locked.flac",
            handlePath: "file://D:\\Music\\locked.flac",
            subsong: 0,
            requestId: 9,
            since: 1700000000000,
        };
        expect(findLockConflicts(["d:/music/locked.flac|subsong:1"], [holder])).toEqual([
            { path: "d:/music/locked.flac|subsong:1", holder },
        ]);
        expect(findLockConflicts(["D:\\Music\\other.flac"], [holder])).toEqual([]);
    });
});

describe("guarded metadata write sequence", () => {
    it("branch 1 (lock conflict): intercepts metadata.write and does not dispatch", async () => {
        const holder = {
            key: "id:ABCD:1234",
            path: "D:\\Music\\song.flac",
            handlePath: "file://D:\\Music\\song.flac",
            subsong: 0,
            requestId: 41,
            since: 1700000001000,
        };
        const call = vi.fn(async (method: string): Promise<BridgeResult> => {
            if (method === "metadata.writeLocks") {
                return { success: true, data: { locks: [holder] } };
            }
            throw new Error(`unexpected bridge call: ${method}`);
        });

        const handler = createGuardedWriteHandler({ call }, "metadata.write");
        const result = await handler({
            path: "d:/music/song.flac",
            tags: { TITLE: "New Title" },
            cueIndex: -1,
        });

        expect(result.isError).toBe(true);
        const body = resultText(result);
        expect(body).toContain("Code: WRITE_LOCKED");
        expect(body).toContain('"requestId":41');
        expect(call).toHaveBeenCalledTimes(1);
        expect(call).toHaveBeenCalledWith("metadata.writeLocks", {});
    });

    it("branch 1 (lock conflict): intercepts metadata.writeBatch when any item conflicts and reports busy list", async () => {
        const holder = {
            key: "path:d:\\music\\b.flac",
            path: "D:\\Music\\b.flac",
            handlePath: "file://D:\\Music\\b.flac",
            subsong: 0,
            requestId: 52,
            since: 1700000002000,
        };
        const call = vi.fn(async (method: string): Promise<BridgeResult> => {
            if (method === "metadata.writeLocks") {
                return { success: true, data: { locks: [holder] } };
            }
            throw new Error(`unexpected bridge call: ${method}`);
        });

        const handler = createGuardedWriteHandler({ call }, "metadata.writeBatch");
        const result = await handler({
            items: [
                { path: "D:\\Music\\a.flac", tags: { TITLE: "A" }, cueIndex: -1 },
                { path: "file://D:\\Music\\b.flac", tags: { TITLE: "B" }, cueIndex: -1 },
            ],
        });

        expect(result.isError).toBe(true);
        const body = resultText(result);
        expect(body).toContain("Code: WRITE_LOCKED");
        expect(body).toContain('"busy"');
        expect(body).toContain('"requestId":52');
        expect(call).toHaveBeenCalledTimes(1);
    });

    it("branch 2 (applied): polls every 200ms until applied and returns synthesized receipt", async () => {
        const clock = createFakeClock();
        let statusPolls = 0;
        const call = vi.fn(async (method: string, params?: Record<string, unknown>): Promise<BridgeResult> => {
            if (method === "metadata.writeLocks") {
                return {
                    success: true,
                    data: {
                        locks: [{ path: "D:\\Music\\unrelated.flac", requestId: 1 }],
                    },
                };
            }
            if (method === "metadata.write") {
                return {
                    success: true,
                    data: {
                        path: params?.path,
                        dispatched: true,
                        tagsSet: 1,
                        tagsRemoved: 0,
                        requestId: 101,
                    },
                };
            }
            if (method === "metadata.writeStatus") {
                statusPolls += 1;
                if (statusPolls < 3) {
                    return { success: true, data: { requestId: 101, phase: "pending" } };
                }
                return {
                    success: true,
                    data: {
                        requestId: 101,
                        phase: "applied",
                        code: 0,
                        status: "success",
                        completedAt: 1700000005000,
                    },
                };
            }
            throw new Error(`unexpected method ${method}`);
        });

        const handler = createGuardedWriteHandler({ call }, "metadata.write", {
            now: clock.now,
            sleep: clock.sleep,
        });
        const result = await handler({
            path: "D:\\Music\\track.flac",
            tags: { TITLE: "Updated" },
            cueIndex: -1,
        });

        expect(result.isError).toBe(false);
        const parsed = JSON.parse(resultText(result));
        expect(parsed).toEqual({
            path: "D:\\Music\\track.flac",
            dispatched: true,
            tagsSet: 1,
            tagsRemoved: 0,
            requestId: 101,
            writeStatus: {
                requestId: 101,
                phase: "applied",
                code: 0,
                status: "success",
                completedAt: 1700000005000,
            },
        });
        expect(clock.sleeps).toEqual([
            DEFAULT_WRITE_POLL_INTERVAL_MS,
            DEFAULT_WRITE_POLL_INTERVAL_MS,
        ]);
        expect(call.mock.calls.map(([m]) => m)).toEqual([
            "metadata.writeLocks",
            "metadata.write",
            "metadata.writeStatus",
            "metadata.writeStatus",
            "metadata.writeStatus",
        ]);
    });

    it("branch 3a (rejected): returns fail-visible isError: true with terminal receipt and no re-dispatch", async () => {
        for (const method of ["metadata.write", "metadata.writeBatch"] as const) {
            const clock = createFakeClock();
            const call = vi.fn(async (calledMethod: string): Promise<BridgeResult> => {
                if (calledMethod === "metadata.writeLocks") return { success: true, data: { locks: [] } };
                if (calledMethod === "metadata.write") {
                    return { success: true, data: { path: "D:\\Music\\ro.flac", dispatched: true, requestId: 202 } };
                }
                if (calledMethod === "metadata.writeBatch") {
                    return { success: true, data: { successCount: 1, failCount: 0, errors: [], requestId: 202 } };
                }
                if (calledMethod === "metadata.writeStatus") {
                    return { success: true, data: { requestId: 202, phase: "rejected", code: 2, status: "error" } };
                }
                throw new Error(`unexpected method ${calledMethod}`);
            });

            const handler = createGuardedWriteHandler({ call }, method, {
                now: clock.now,
                sleep: clock.sleep,
            });
            const params = method === "metadata.write"
                ? { path: "D:\\Music\\ro.flac", tags: { TITLE: "X" }, cueIndex: -1 }
                : { items: [{ path: "D:\\Music\\ro.flac", tags: { TITLE: "X" }, cueIndex: -1 }] };
            const result = await handler(params);

            expect(result.isError, method).toBe(true);
            const parsed = JSON.parse(resultText(result));
            expect(parsed.requestId, method).toBe(202);
            expect(parsed.writeStatus, method).toEqual({
                requestId: 202,
                phase: "rejected",
                code: 2,
                status: "error",
            });
            expect(clock.sleeps, method).toEqual([]);
            expect(call.mock.calls.filter(([m]) => m === method), method).toHaveLength(1);
        }
    });

    it("branch 3b (cancelled): returns isError: false while preserving writeStatus.phase cancelled", async () => {
        const clock = createFakeClock();
        const call = vi.fn(async (method: string): Promise<BridgeResult> => {
            if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
            if (method === "metadata.write") {
                return { success: true, data: { path: "D:\\Music\\ro.flac", dispatched: true, requestId: 203 } };
            }
            if (method === "metadata.writeStatus") {
                return { success: true, data: { requestId: 203, phase: "cancelled", code: 1, status: "aborted" } };
            }
            throw new Error(`unexpected method ${method}`);
        });

        const handler = createGuardedWriteHandler({ call }, "metadata.write", {
            now: clock.now,
            sleep: clock.sleep,
        });
        const result = await handler({ path: "D:\\Music\\ro.flac", tags: { TITLE: "X" }, cueIndex: -1 });

        expect(result.isError).toBe(false);
        const parsed = JSON.parse(resultText(result));
        expect(parsed.requestId).toBe(203);
        expect(parsed.writeStatus).toEqual({
            requestId: 203,
            phase: "cancelled",
            code: 1,
            status: "aborted",
        });
        expect(clock.sleeps).toEqual([]);
        expect(call.mock.calls.filter(([m]) => m === "metadata.write")).toHaveLength(1);
    });

    it("branch 4 (polling timeout): stops at 8000ms budget, returns pending with requestId, and never re-dispatches", async () => {
        const clock = createFakeClock();
        const call = vi.fn(async (method: string): Promise<BridgeResult> => {
            if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
            if (method === "metadata.writeBatch") {
                return {
                    success: true,
                    data: { successCount: 2, failCount: 0, errors: [], requestId: 303 },
                };
            }
            if (method === "metadata.writeStatus") {
                return { success: true, data: { requestId: 303, phase: "pending", dispatchedAt: 1700000010000 } };
            }
            throw new Error(`unexpected method ${method}`);
        });

        const handler = createGuardedWriteHandler({ call }, "metadata.writeBatch", {
            now: clock.now,
            sleep: clock.sleep,
        });
        const result = await handler({
            items: [
                { path: "D:\\Music\\1.flac", tags: { ALBUM: "X" }, cueIndex: -1 },
                { path: "D:\\Music\\2.flac", tags: { ALBUM: "X" }, cueIndex: -1 },
            ],
        });

        expect(result.isError).toBe(false);
        const parsed = JSON.parse(resultText(result));
        expect(parsed.requestId).toBe(303);
        expect(parsed.writeStatus).toEqual({
            requestId: 303,
            phase: "pending",
            dispatchedAt: 1700000010000,
        });
        expect(clock.elapsed()).toBe(DEFAULT_WRITE_POLL_BUDGET_MS);
        expect(clock.sleeps.every((ms) => ms === DEFAULT_WRITE_POLL_INTERVAL_MS)).toBe(true);
        expect(clock.sleeps).toHaveLength(DEFAULT_WRITE_POLL_BUDGET_MS / DEFAULT_WRITE_POLL_INTERVAL_MS);
        // Exactly one dispatch — never retried on timeout.
        expect(call.mock.calls.filter(([m]) => m === "metadata.writeBatch")).toHaveLength(1);
    });

    it("enforces write guard in both user and dev profiles and honors maxResponseChars", async () => {
        for (const profile of ["user", "dev"] as const) {
            const clock = createFakeClock();
            const h = await createTrackWriteHarness(
                async (method) => {
                    if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
                    if (method === "metadata.write") {
                        return {
                            success: true,
                            data: { path: "D:\\Music\\a.flac", dispatched: true, note: "x".repeat(80), requestId: 77 },
                        };
                    }
                    if (method === "metadata.writeStatus") {
                        return { success: true, data: { requestId: 77, phase: "applied", code: 0, status: "success" } };
                    }
                    return { success: true, data: { ok: true } };
                },
                {
                    profile,
                    maxResponseChars: 50,
                    writeGuard: { now: clock.now, sleep: clock.sleep },
                }
            );
            try {
                const res = await h.client.callTool({
                    name: "fb2k_track_write",
                    arguments: {
                        action: "metadata.write",
                        path: "D:\\Music\\a.flac",
                        tags: { TITLE: "Hello" },
                    },
                });
                expect(res.isError, profile).toBe(false);
                const body = resultText(res);
                expect(body.length, profile).toBeLessThanOrEqual(50);
                expect(JSON.parse(body), profile).toMatchObject({ truncated: true });
                expect(h.call.mock.calls.map(([m]) => m), profile).toEqual([
                    "metadata.writeLocks",
                    "metadata.write",
                    "metadata.writeStatus",
                ]);
            } finally {
                await h.close();
            }
        }
    });

    it("skips writeStatus polling on undispatched no-op receipts and fails closed when writeLocks errors", async () => {
        const noOpCall = vi.fn(async (method: string): Promise<BridgeResult> => {
            if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
            if (method === "metadata.write") {
                return { success: true, data: { path: "D:\\Music\\a.flac", note: "No tags to update", requestId: 88 } };
            }
            throw new Error(`unexpected call ${method}`);
        });
        const noOpHandler = createGuardedWriteHandler({ call: noOpCall }, "metadata.write");
        const noOpRes = await noOpHandler({ path: "D:\\Music\\a.flac", tags: {}, cueIndex: -1 });
        expect(noOpRes.isError).not.toBe(true);
        expect(JSON.parse(resultText(noOpRes))).toEqual({
            path: "D:\\Music\\a.flac",
            note: "No tags to update",
            requestId: 88,
        });
        expect(noOpCall.mock.calls.map(([m]) => m)).toEqual(["metadata.writeLocks", "metadata.write"]);

        const failedLocksCall = vi.fn(async (): Promise<BridgeResult> => ({
            success: false,
            error: "CDP disconnected",
        }));
        const failHandler = createGuardedWriteHandler({ call: failedLocksCall }, "metadata.write");
        const failRes = await failHandler({ path: "D:\\Music\\a.flac", tags: { TITLE: "A" }, cueIndex: -1 });
        expect(failRes.isError).toBe(true);
        expect(resultText(failRes)).toContain("Error: CDP disconnected");
        expect(failedLocksCall).toHaveBeenCalledTimes(1);
    });

    it("propagates fail-visible isError over MCP transport for rejected writes in user and dev profiles", async () => {
        for (const profile of ["user", "dev"] as const) {
            const clock = createFakeClock();
            const h = await createTrackWriteHarness(
                async (method) => {
                    if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
                    if (method === "metadata.write") {
                        return { success: true, data: { path: "D:\\Music\\ro.flac", dispatched: true, requestId: 91 } };
                    }
                    if (method === "metadata.writeStatus") {
                        return { success: true, data: { requestId: 91, phase: "rejected", code: 2, status: "error" } };
                    }
                    return { success: true, data: { ok: true } };
                },
                {
                    profile,
                    writeGuard: { now: clock.now, sleep: clock.sleep },
                }
            );
            try {
                const res = await h.client.callTool({
                    name: "fb2k_track_write",
                    arguments: {
                        action: "metadata.write",
                        path: "D:\\Music\\ro.flac",
                        tags: { TITLE: "Blocked" },
                    },
                });
                expect(res.isError, profile).toBe(true);
                const parsed = JSON.parse(resultText(res));
                expect(parsed.requestId, profile).toBe(91);
                expect(parsed.writeStatus.phase, profile).toBe("rejected");
            } finally {
                await h.close();
            }
        }
    });
});

describe("cloud preflight: allowHydration profile defaults, dryRun, and hydration gate", () => {
    it("resolveAllowHydration injects false for user, true for dev, and respects explicit overrides", () => {
        expect(resolveAllowHydration({}, "user")).toBe(false);
        expect(resolveAllowHydration({}, "dev")).toBe(true);
        expect(resolveAllowHydration({})).toBe(false);
        expect(resolveAllowHydration({ allowHydration: true }, "user")).toBe(true);
        expect(resolveAllowHydration({ allowHydration: false }, "user")).toBe(false);
        expect(resolveAllowHydration({ allowHydration: false }, "dev")).toBe(false);
        expect(resolveAllowHydration({ allowHydration: true }, "dev")).toBe(true);
    });

    it("injects profile-based allowHydration defaults and honors explicit overrides over MCP transport", async () => {
        const cases: Array<{
            profile: ToolProfile;
            action: "metadata.write" | "metadata.writeBatch";
            explicit?: boolean;
            expected: boolean;
        }> = [
            { profile: "user", action: "metadata.write", expected: false },
            { profile: "dev", action: "metadata.write", expected: true },
            { profile: "user", action: "metadata.write", explicit: true, expected: true },
            { profile: "dev", action: "metadata.write", explicit: false, expected: false },
            { profile: "user", action: "metadata.writeBatch", expected: false },
            { profile: "dev", action: "metadata.writeBatch", expected: true },
            { profile: "user", action: "metadata.writeBatch", explicit: true, expected: true },
            { profile: "dev", action: "metadata.writeBatch", explicit: false, expected: false },
        ];

        for (const tc of cases) {
            const label = `${tc.profile}:${tc.action}:explicit=${String(tc.explicit)}`;
            const clock = createFakeClock();
            const receivedParams: Array<Record<string, unknown> | undefined> = [];
            const h = await createTrackWriteHarness(
                async (method, params) => {
                    if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
                    if (method === "metadata.write") {
                        receivedParams.push(params);
                        return { success: true, data: { path: "D:\\OneDrive\\a.flac", dispatched: true, requestId: 501 } };
                    }
                    if (method === "metadata.writeBatch") {
                        receivedParams.push(params);
                        return { success: true, data: { successCount: 1, failCount: 0, errors: [], requestId: 502 } };
                    }
                    if (method === "metadata.writeStatus") {
                        return { success: true, data: { requestId: params?.requestId, phase: "applied", code: 0, status: "success" } };
                    }
                    throw new Error(`unexpected method ${method}`);
                },
                {
                    profile: tc.profile,
                    writeGuard: { now: clock.now, sleep: clock.sleep },
                }
            );
            try {
                const args: Record<string, unknown> = tc.action === "metadata.write"
                    ? { action: tc.action, path: "D:\\OneDrive\\a.flac", tags: { TITLE: "T" } }
                    : { action: tc.action, items: [{ path: "D:\\OneDrive\\a.flac", tags: { TITLE: "T" } }] };
                if (tc.explicit !== undefined) {
                    args.allowHydration = tc.explicit;
                }
                const res = await h.client.callTool({ name: "fb2k_track_write", arguments: args });
                expect(res.isError, label).toBe(false);
                expect(receivedParams, label).toHaveLength(1);
                expect(receivedParams[0]?.allowHydration, label).toBe(tc.expected);
            } finally {
                await h.close();
            }
        }
    });

    it("dryRun returns preflight summary directly without writeLocks or writeStatus polling", async () => {
        const preflightPayload = {
            trackCount: 3,
            fileCount: 2,
            estimatedBytes: 42000000,
            unknown: 1,
            toHydrateTotal: 52,
            truncated: true,
            toHydrate: [
                {
                    path: "D:\\OneDrive\\disc.cue|subsong:1",
                    filePath: "D:\\OneDrive\\disc.cue",
                    trackCount: 2,
                    estimatedBytes: 42000000,
                    attrs: 0x00400000,
                },
            ],
        };

        for (const action of ["metadata.write", "metadata.writeBatch"] as const) {
            const h = await createTrackWriteHarness(
                async (method, params) => {
                    if (method === "metadata.writeLocks" || method === "metadata.writeStatus") {
                        throw new Error(`dryRun must not call ${method}`);
                    }
                    expect(params?.dryRun).toBe(true);
                    if (method === "metadata.write") {
                        return {
                            success: true,
                            data: {
                                path: "D:\\OneDrive\\disc.cue|subsong:1",
                                note: "Dry run: preflight completed, no write dispatched.",
                                dispatched: false,
                                dryRun: true,
                                requestId: 601,
                                preflight: preflightPayload,
                            },
                        };
                    }
                    if (method === "metadata.writeBatch") {
                        return {
                            success: true,
                            data: {
                                successCount: 0,
                                failCount: 0,
                                errors: [],
                                requestId: 602,
                                dryRun: true,
                                preflight: preflightPayload,
                            },
                        };
                    }
                    throw new Error(`unexpected method ${method}`);
                },
                { profile: "user" }
            );
            try {
                const args = action === "metadata.write"
                    ? { action, path: "D:\\OneDrive\\disc.cue|subsong:1", tags: { TITLE: "X" }, dryRun: true }
                    : {
                        action,
                        items: [
                            { path: "D:\\OneDrive\\disc.cue|subsong:1", tags: { TITLE: "X" } },
                            { path: "D:\\OneDrive\\disc.cue|subsong:2", tags: { TITLE: "Y" } },
                            { path: "http://stream.example/live.mp3", tags: { TITLE: "Z" } },
                        ],
                        dryRun: true,
                    };
                const res = await h.client.callTool({ name: "fb2k_track_write", arguments: args });
                expect(res.isError, action).not.toBe(true);
                const parsed = JSON.parse(resultText(res));
                expect(parsed.dryRun, action).toBe(true);
                expect(parsed.preflight, action).toEqual(preflightPayload);
                expect(h.call.mock.calls.map(([m]) => m), action).toEqual([action]);
            } finally {
                await h.close();
            }
        }
    });

    it("surfaces structured CLOUD_HYDRATION_REQUIRED gate errors (preflight and pre-dispatch TOCTOU) without polling", async () => {
        for (const stage of ["preflight", "pre-dispatch"] as const) {
            const details = {
                stage,
                trackCount: 2,
                fileCount: 1,
                estimatedBytes: 12345678,
                unknown: 0,
                toHydrateTotal: 1,
                truncated: false,
                toHydrate: [
                    {
                        path: "D:\\OneDrive\\album.flac|subsong:1",
                        filePath: "D:\\OneDrive\\album.flac",
                        trackCount: 2,
                        estimatedBytes: 12345678,
                        attrs: 0x00400000,
                    },
                ],
            };
            const h = await createTrackWriteHarness(
                async (method, params) => {
                    if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
                    if (method === "metadata.writeBatch") {
                        expect(params?.allowHydration).toBe(false);
                        return {
                            success: false,
                            error: "Target file is a cloud placeholder and requires hydration; pass allowHydration: true to proceed",
                            code: "CLOUD_HYDRATION_REQUIRED",
                            details,
                        };
                    }
                    throw new Error(`unexpected method ${method}`);
                },
                { profile: "user" }
            );
            try {
                const res = await h.client.callTool({
                    name: "fb2k_track_write",
                    arguments: {
                        action: "metadata.writeBatch",
                        items: [
                            { path: "D:\\OneDrive\\album.flac|subsong:1", tags: { TITLE: "One" } },
                            { path: "D:\\OneDrive\\album.flac|subsong:2", tags: { TITLE: "Two" } },
                        ],
                    },
                });
                expect(res.isError, stage).toBe(true);
                const body = resultText(res);
                expect(body, stage).toContain("Code: CLOUD_HYDRATION_REQUIRED");
                const detailsMatch = /^Details:\s*(.+)$/m.exec(body);
                expect(detailsMatch, stage).not.toBeNull();
                expect(JSON.parse(detailsMatch![1]), stage).toEqual(details);
                expect(h.call.mock.calls.map(([m]) => m), stage).toEqual([
                    "metadata.writeLocks",
                    "metadata.writeBatch",
                ]);
            } finally {
                await h.close();
            }
        }
    });
});

describe("fb2k_lyrics write-guard integration", () => {
    it("includes lyrics.save in GUARDED_WRITE_METHODS", () => {
        expect(GUARDED_WRITE_METHODS.has("lyrics.save")).toBe(true);
        expect(isGuardedWriteMethod("lyrics.save")).toBe(true);
        expect(isGuardedWriteMethod("lyrics.get")).toBe(false);
        expect(isGuardedWriteMethod("lyrics.exists")).toBe(false);
    });

    it("wraps lyrics.save in writeLocks -> lyrics.save -> writeStatus and injects profile allowHydration defaults", async () => {
        const cases: Array<{
            profile: ToolProfile;
            explicit?: boolean;
            expectedAllowHydration: boolean;
            target?: string[];
        }> = [
            { profile: "user", expectedAllowHydration: false },
            { profile: "dev", expectedAllowHydration: true },
            { profile: "user", explicit: true, expectedAllowHydration: true, target: ["file"] },
            { profile: "dev", explicit: false, expectedAllowHydration: false, target: ["embedded"] },
        ];

        for (const tc of cases) {
            const label = `${tc.profile}:explicit=${String(tc.explicit)}`;
            const clock = createFakeClock();
            let statusPolls = 0;
            const receivedParams: Array<Record<string, unknown> | undefined> = [];
            const h = await createTrackWriteHarness(
                async (method, params) => {
                    if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
                    if (method === "lyrics.save") {
                        receivedParams.push(params);
                        if (tc.target?.[0] === "embedded") {
                            return {
                                success: true,
                                data: {
                                    dispatched: true,
                                    path: "D:\\Music\\song.flac",
                                    requestId: 702,
                                },
                            };
                        }
                        return {
                            success: true,
                            data: {
                                savedTo: "D:\\Music\\song.lrc",
                                requestId: 701,
                            },
                        };
                    }
                    if (method === "metadata.writeStatus") {
                        statusPolls += 1;
                        if (tc.target?.[0] === "embedded" && statusPolls === 1) {
                            return { success: true, data: { requestId: params?.requestId, phase: "pending" } };
                        }
                        return {
                            success: true,
                            data: { requestId: params?.requestId, phase: "applied", code: 0, status: "success" },
                        };
                    }
                    throw new Error(`unexpected method ${method}`);
                },
                {
                    profile: tc.profile,
                    writeGuard: { now: clock.now, sleep: clock.sleep },
                }
            );
            try {
                const args: Record<string, unknown> = {
                    action: "lyrics.save",
                    path: "D:\\Music\\song.flac",
                    lyrics: "[00:01.00]Hello",
                };
                if (tc.target) args.target = tc.target;
                if (tc.explicit !== undefined) args.allowHydration = tc.explicit;

                const res = await h.client.callTool({ name: "fb2k_lyrics", arguments: args });
                expect(res.isError, label).toBe(false);
                expect(receivedParams, label).toHaveLength(1);
                expect(receivedParams[0]?.allowHydration, label).toBe(tc.expectedAllowHydration);

                const parsed = JSON.parse(resultText(res));
                expect(parsed.writeStatus.phase, label).toBe("applied");
                expect(h.call.mock.calls[0]?.[0], label).toBe("metadata.writeLocks");
                expect(h.call.mock.calls[1]?.[0], label).toBe("lyrics.save");
                expect(h.call.mock.calls[2]?.[0], label).toBe("metadata.writeStatus");
            } finally {
                await h.close();
            }
        }
    });

    it("aborts lyrics.save with WRITE_LOCKED when audio path or explicit sidecar .lrc path is locked", async () => {
        const audioHolder = {
            key: "path:d:\\music\\song.flac",
            path: "D:\\Music\\song.flac",
            handlePath: "file://D:\\Music\\song.flac",
            subsong: 0,
            requestId: 801,
            since: 1700000000000,
        };
        const sidecarHolder = {
            key: "path:d:\\music\\custom.lrc",
            path: "D:\\Music\\custom.lrc",
            handlePath: "D:\\Music\\custom.lrc",
            subsong: 0,
            requestId: 802,
            since: 1700000000100,
        };

        for (const tc of [
            {
                name: "audio-lock",
                locks: [audioHolder],
                args: { action: "lyrics.save", path: "D:\\Music\\song.flac", lyrics: "line" },
                expectedHolderId: 801,
            },
            {
                name: "sidecar-lock",
                locks: [sidecarHolder],
                args: {
                    action: "lyrics.save",
                    path: "D:\\Music\\song.flac",
                    filename: "custom.lrc",
                    lyrics: "line",
                },
                expectedHolderId: 802,
            },
        ]) {
            const h = await createTrackWriteHarness(
                async (method) => {
                    if (method === "metadata.writeLocks") return { success: true, data: { locks: tc.locks } };
                    throw new Error(`must not call ${method} on lock conflict`);
                },
                { profile: "user" }
            );
            try {
                const res = await h.client.callTool({ name: "fb2k_lyrics", arguments: tc.args });
                expect(res.isError, tc.name).toBe(true);
                const body = resultText(res);
                expect(body, tc.name).toContain("Code: WRITE_LOCKED");
                expect(body, tc.name).toContain(String(tc.expectedHolderId));
                expect(h.call.mock.calls.map(([m]) => m), tc.name).toEqual(["metadata.writeLocks"]);
            } finally {
                await h.close();
            }
        }
    });

    it("surfaces host CLOUD_HYDRATION_REQUIRED refusal on lyrics.save without polling writeStatus", async () => {
        const details = {
            stage: "preflight",
            trackCount: 1,
            fileCount: 1,
            estimatedBytes: 25000000,
            unknown: 0,
            toHydrateTotal: 1,
            truncated: false,
            toHydrate: [
                {
                    path: "D:\\OneDrive\\song.flac",
                    filePath: "D:\\OneDrive\\song.flac",
                    trackCount: 1,
                    estimatedBytes: 25000000,
                    attrs: 0x00400000,
                },
            ],
        };
        const h = await createTrackWriteHarness(
            async (method, params) => {
                if (method === "metadata.writeLocks") return { success: true, data: { locks: [] } };
                if (method === "lyrics.save") {
                    expect(params?.allowHydration).toBe(false);
                    return {
                        success: false,
                        error: "Target file is a cloud placeholder and requires hydration; pass allowHydration: true to proceed",
                        code: "CLOUD_HYDRATION_REQUIRED",
                        details,
                    };
                }
                throw new Error(`unexpected method ${method}`);
            },
            { profile: "user" }
        );
        try {
            const res = await h.client.callTool({
                name: "fb2k_lyrics",
                arguments: {
                    action: "lyrics.save",
                    path: "D:\\OneDrive\\song.flac",
                    lyrics: "[00:01.00]No hydration",
                },
            });
            expect(res.isError).toBe(true);
            const body = resultText(res);
            expect(body).toContain("Code: CLOUD_HYDRATION_REQUIRED");
            const detailsMatch = /^Details:\s*(.+)$/m.exec(body);
            expect(detailsMatch).not.toBeNull();
            expect(JSON.parse(detailsMatch![1])).toEqual(details);
            expect(h.call.mock.calls.map(([m]) => m)).toEqual([
                "metadata.writeLocks",
                "lyrics.save",
            ]);
        } finally {
            await h.close();
        }
    });

    it("keeps lyrics.get and lyrics.exists unguarded (no writeLocks/writeStatus, no allowHydration) while injecting allowOutsideMediaLibrary", async () => {
        const h = await createTrackWriteHarness(
            async (method, params) => {
                if (method === "lyrics.get") {
                    expect(params).not.toHaveProperty("allowHydration");
                    expect(params?.allowOutsideMediaLibrary).toBe(false);
                    return { success: true, data: { available: true, path: "D:\\Music\\a.flac", lyrics: "hi" } };
                }
                if (method === "lyrics.exists") {
                    expect(params).not.toHaveProperty("allowHydration");
                    expect(params?.allowOutsideMediaLibrary).toBe(false);
                    return { success: true, data: { exists: true, sources: ["file:a.lrc"] } };
                }
                throw new Error(`unexpected method ${method}`);
            },
            { profile: "user" }
        );
        try {
            const getRes = await h.client.callTool({
                name: "fb2k_lyrics",
                arguments: { action: "lyrics.get", path: "D:\\Music\\a.flac" },
            });
            expect(getRes.isError).not.toBe(true);

            const existsRes = await h.client.callTool({
                name: "fb2k_lyrics",
                arguments: { action: "lyrics.exists", path: "D:\\Music\\a.flac" },
            });
            expect(existsRes.isError).not.toBe(true);
            expect(h.call.mock.calls.map(([m]) => m)).toEqual(["lyrics.get", "lyrics.exists"]);
        } finally {
            await h.close();
        }
    });

    it("resolves allowOutsideMediaLibrary defaults by profile and honors explicit overrides", () => {
        expect([...LYRICS_PATH_SCOPED_METHODS]).toEqual([
            "lyrics.get",
            "lyrics.exists",
            "lyrics.save",
        ]);
        expect(isLyricsPathScopedMethod("lyrics.get")).toBe(true);
        expect(isLyricsPathScopedMethod("lyrics.exists")).toBe(true);
        expect(isLyricsPathScopedMethod("lyrics.save")).toBe(true);
        expect(isLyricsPathScopedMethod("metadata.write")).toBe(false);

        expect(resolveAllowOutsideMediaLibrary({}, "user")).toBe(false);
        expect(resolveAllowOutsideMediaLibrary({}, "dev")).toBe(true);
        expect(resolveAllowOutsideMediaLibrary({})).toBe(false);
        expect(resolveAllowOutsideMediaLibrary({ allowOutsideMediaLibrary: true }, "user")).toBe(true);
        expect(resolveAllowOutsideMediaLibrary({ allowOutsideMediaLibrary: false }, "dev")).toBe(false);
    });

    it("injects profile allowOutsideMediaLibrary defaults (user->false, dev->true, explicit override) on lyrics.get, lyrics.exists, and lyrics.save", async () => {
        expect(GUARDED_WRITE_METHODS.has("lyrics.save")).toBe(true);

        const matrix: Array<{
            profile: ToolProfile;
            explicit?: boolean;
            expected: boolean;
        }> = [
            { profile: "user", expected: false },
            { profile: "dev", expected: true },
            { profile: "user", explicit: true, expected: true },
            { profile: "dev", explicit: false, expected: false },
        ];

        for (const tc of matrix) {
            const label = `${tc.profile}:explicit=${String(tc.explicit)}`;
            const clock = createFakeClock();
            const captured = new Map<string, Record<string, unknown> | undefined>();
            const h = await createTrackWriteHarness(
                async (method, params) => {
                    if (method === "lyrics.get") {
                        captured.set(method, params);
                        return { success: true, data: { available: false, path: "D:\\Music\\song.flac" } };
                    }
                    if (method === "lyrics.exists") {
                        captured.set(method, params);
                        return { success: true, data: { exists: false, sources: [] } };
                    }
                    if (method === "metadata.writeLocks") {
                        return { success: true, data: { locks: [] } };
                    }
                    if (method === "lyrics.save") {
                        captured.set(method, params);
                        return { success: true, data: { savedTo: "D:\\Music\\song.lrc", requestId: 901 } };
                    }
                    if (method === "metadata.writeStatus") {
                        return {
                            success: true,
                            data: { requestId: 901, phase: "applied", code: 0, status: "success" },
                        };
                    }
                    throw new Error(`unexpected method ${method}`);
                },
                {
                    profile: tc.profile,
                    writeGuard: { now: clock.now, sleep: clock.sleep },
                }
            );
            try {
                const override = tc.explicit !== undefined ? { allowOutsideMediaLibrary: tc.explicit } : {};

                const getRes = await h.client.callTool({
                    name: "fb2k_lyrics",
                    arguments: { action: "lyrics.get", path: "D:\\Music\\song.flac", ...override },
                });
                expect(getRes.isError, `${label}:get`).not.toBe(true);
                expect(captured.get("lyrics.get")?.allowOutsideMediaLibrary, `${label}:get`).toBe(tc.expected);

                const existsRes = await h.client.callTool({
                    name: "fb2k_lyrics",
                    arguments: { action: "lyrics.exists", path: "D:\\Music\\song.flac", ...override },
                });
                expect(existsRes.isError, `${label}:exists`).not.toBe(true);
                expect(captured.get("lyrics.exists")?.allowOutsideMediaLibrary, `${label}:exists`).toBe(tc.expected);

                const saveRes = await h.client.callTool({
                    name: "fb2k_lyrics",
                    arguments: {
                        action: "lyrics.save",
                        path: "D:\\Music\\song.flac",
                        lyrics: "[00:01.00]Scoped",
                        ...override,
                    },
                });
                expect(saveRes.isError, `${label}:save`).toBe(false);
                expect(captured.get("lyrics.save")?.allowOutsideMediaLibrary, `${label}:save`).toBe(tc.expected);
                expect(captured.get("lyrics.save")?.allowHydration, `${label}:save-hydration`).toBe(
                    tc.profile === "dev"
                );
                expect(h.call.mock.calls.map(([m]) => m), label).toEqual([
                    "lyrics.get",
                    "lyrics.exists",
                    "metadata.writeLocks",
                    "lyrics.save",
                    "metadata.writeStatus",
                ]);
            } finally {
                await h.close();
            }
        }
    });

    it("does not inject allowOutsideMediaLibrary into non-lyrics guarded writes", async () => {
        const received: Array<Record<string, unknown> | undefined> = [];
        const h = await createTrackWriteHarness(
            async (method, params) => {
                if (method === "metadata.write") {
                    received.push(params);
                    return { success: true, data: { dryRun: true, trackCount: 1 } };
                }
                throw new Error(`unexpected method ${method}`);
            },
            { profile: "user" }
        );
        try {
            const res = await h.client.callTool({
                name: "fb2k_track_write",
                arguments: {
                    action: "metadata.write",
                    path: "D:\\Music\\song.flac",
                    tags: { TITLE: "A" },
                    dryRun: true,
                },
            });
            expect(res.isError).not.toBe(true);
            expect(received).toHaveLength(1);
            expect(received[0]).not.toHaveProperty("allowOutsideMediaLibrary");
            expect(received[0]?.allowHydration).toBe(false);
        } finally {
            await h.close();
        }
    });
});
