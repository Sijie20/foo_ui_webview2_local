import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { InMemoryTransport } from "@modelcontextprotocol/sdk/inMemory.js";
import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { describe, expect, it, vi } from "vitest";

import {
    createActionToolHandler,
    DEV_ONLY_ACTIONS,
    filterToolsForProfile,
    guardBridgeTransport,
    registerServerTools,
    resolveToolProfile,
    type ServerToolOptions,
} from "../src/bridge-tools.js";
import { bridgeTools } from "../src/generated/bridge-tools.js";
import { PAGE_EVALUATE, PAGE_INSPECT } from "../src/page-tools.js";
import { buildToolInputSchema } from "../src/tool-schema.js";
import type { ToolDefinition } from "../src/types.js";

function text(result: Awaited<ReturnType<Client["callTool"]>>): string {
    return (result.content as Array<{ type: string; text?: string }>)
        .map((c) => c.text ?? "")
        .join("\n");
}

async function createProfileHarness(options: ServerToolOptions) {
    const server = new McpServer({ name: "profile-test-server", version: "1.0.0" });
    const client = new Client(
        { name: "profile-test-client", version: "1.0.0" },
        { capabilities: {} }
    );
    const bridge = {
        call: vi.fn().mockResolvedValue({ success: true, data: { ok: true } }),
        screenshot: vi.fn().mockResolvedValue("iVBORw0KGgo="),
        evaluate: vi.fn().mockResolvedValue({ ok: true }),
        getConsoleMessages: vi.fn().mockResolvedValue([]),
    };
    const registered = registerServerTools(server, bridge, bridgeTools, options);
    const [clientTransport, serverTransport] = InMemoryTransport.createLinkedPair();
    await server.connect(guardBridgeTransport(serverTransport));
    await client.connect(clientTransport);
    return {
        client,
        bridge,
        registered,
        async close() {
            await client.close();
            await server.close();
        },
    };
}

describe("resolveToolProfile", () => {
    it("defaults undefined, empty string, and 'user' to 'user' without warning", () => {
        const warn = vi.fn();
        expect(resolveToolProfile(undefined, warn)).toBe("user");
        expect(resolveToolProfile("", warn)).toBe("user");
        expect(resolveToolProfile("user", warn)).toBe("user");
        expect(warn).not.toHaveBeenCalled();
    });

    it("accepts 'dev' without warning", () => {
        const warn = vi.fn();
        expect(resolveToolProfile("dev", warn)).toBe("dev");
        expect(warn).not.toHaveBeenCalled();
    });

    it("warns and falls back to 'user' (fail-closed) on invalid values", () => {
        for (const raw of ["DEV", "User", "admin", " user ", "1", "true"]) {
            const warn = vi.fn();
            expect(resolveToolProfile(raw, warn), raw).toBe("user");
            expect(warn, raw).toHaveBeenCalledTimes(1);
            expect(warn).toHaveBeenCalledWith(
                expect.stringMatching(/FB2K_TOOL_PROFILE/),
                { value: raw }
            );
        }
    });
});

describe("filterToolsForProfile", () => {
    it("passes through all 100 actions unchanged in dev profile", () => {
        const filtered = filterToolsForProfile(bridgeTools, "dev");
        expect(filtered).toBe(bridgeTools);
        const allActions = filtered.flatMap((t) => Object.keys(t.actions));
        expect(allActions).toHaveLength(100);
        const trackRead = filtered.find((t) => t.name === "fb2k_track_read");
        expect(Object.keys(trackRead!.actions)).toHaveLength(9);
        expect(trackRead!.actions).toHaveProperty("metadata.readRaw");
        expect(trackRead!.actions).toHaveProperty("metadata.identity");
        const playlistSelect = filtered.find((t) => t.name === "fb2k_playlist_select");
        expect(Object.keys(playlistSelect!.actions)).toEqual([
            "playlist.setActive",
            "playlist.setSelection",
            "playlist.selectAll",
            "playlist.deselectAll",
            "playlist.setFocusedTrack",
        ]);
        const libraryRead = filtered.find((t) => t.name === "fb2k_library_read");
        expect(libraryRead!.actions).toHaveProperty("library.countByField");
        const lyricsTool = filtered.find((t) => t.name === "fb2k_lyrics");
        expect(Object.keys(lyricsTool!.actions)).toEqual([
            "lyrics.get",
            "lyrics.exists",
            "lyrics.save",
        ]);
    });

    it("prunes DEV_ONLY_ACTIONS from actions, enum, properties, and description in user profile without mutating source", () => {
        const filtered = filterToolsForProfile(bridgeTools, "user");
        expect(filtered).toHaveLength(bridgeTools.length);

        const allActions = filtered.flatMap((t) => Object.keys(t.actions));
        expect(allActions).toHaveLength(100 - DEV_ONLY_ACTIONS.size);
        for (const devAction of DEV_ONLY_ACTIONS) {
            expect(allActions).not.toContain(devAction);
        }
        const libraryRead = filtered.find((t) => t.name === "fb2k_library_read")!;
        expect(libraryRead.actions).toHaveProperty("library.countByField");
        const lyricsTool = filtered.find((t) => t.name === "fb2k_lyrics")!;
        expect(Object.keys(lyricsTool.actions)).toEqual([
            "lyrics.get",
            "lyrics.exists",
            "lyrics.save",
        ]);

        const trackRead = filtered.find((t) => t.name === "fb2k_track_read")!;
        expect(Object.keys(trackRead.actions)).toEqual([
            "metadata.read",
            "metadata.readBatch",
            "metadata.writeStatus",
            "metadata.writeLocks",
            "rating.get",
            "artwork.getForTrack",
            "artwork.getCurrent",
        ]);
        const actionProp = trackRead.inputSchema.properties.action;
        expect(actionProp.type === "string" ? actionProp.enum : undefined).toEqual(
            Object.keys(trackRead.actions)
        );
        expect(trackRead.description).toContain("- metadata.read(path, cueIndex?):");
        expect(trackRead.description).not.toContain("- metadata.readRaw");
        expect(trackRead.description).not.toContain("- metadata.identity");

        const playlistSelect = filtered.find((t) => t.name === "fb2k_playlist_select")!;
        expect(Object.keys(playlistSelect.actions)).toEqual([
            "playlist.setActive",
            "playlist.selectAll",
            "playlist.setFocusedTrack",
        ]);
        const playlistSelectActionProp = playlistSelect.inputSchema.properties.action;
        expect(
            playlistSelectActionProp.type === "string" ? playlistSelectActionProp.enum : undefined
        ).toEqual(Object.keys(playlistSelect.actions));
        expect(playlistSelect.inputSchema.properties).not.toHaveProperty("indices");
        expect(playlistSelect.inputSchema.properties).not.toHaveProperty("clearOthers");
        expect(playlistSelect.description).toContain("- playlist.setActive");
        expect(playlistSelect.description).toContain("- playlist.selectAll");
        expect(playlistSelect.description).toContain("- playlist.setFocusedTrack");
        expect(playlistSelect.description).not.toContain("- playlist.setSelection");
        expect(playlistSelect.description).not.toContain("- playlist.deselectAll");

        // All buildToolInputSchema invariants still hold for every pruned tool and action.
        for (const t of filtered) {
            expect(() => buildToolInputSchema(t.inputSchema), t.name).not.toThrow();
            const union = new Set(
                Object.values(t.actions).flatMap((a) => Object.keys(a.inputSchema.properties))
            );
            expect(new Set(Object.keys(t.inputSchema.properties)), t.name).toEqual(
                new Set(["action", ...union])
            );
            for (const [api, action] of Object.entries(t.actions)) {
                expect(() => buildToolInputSchema(action.inputSchema), api).not.toThrow();
            }
        }

        // Source generated bridgeTools remains untouched.
        const rawTrackRead = bridgeTools.find((t) => t.name === "fb2k_track_read")!;
        expect(Object.keys(rawTrackRead.actions)).toHaveLength(9);
        expect(rawTrackRead.description).toContain("- metadata.readRaw");
        expect(rawTrackRead.description).toContain("- metadata.identity");
        const rawPlaylistSelect = bridgeTools.find((t) => t.name === "fb2k_playlist_select")!;
        expect(Object.keys(rawPlaylistSelect.actions)).toHaveLength(5);
        expect(rawPlaylistSelect.description).toContain("- playlist.setSelection");
        expect(rawPlaylistSelect.description).toContain("- playlist.deselectAll");
    });

    it("drops orphan parameters exclusive to pruned actions and omits tools with zero remaining actions", () => {
        const syntheticTools: ToolDefinition[] = [
            {
                name: "fb2k_mixed_synthetic",
                description: [
                    "Synthetic tool.",
                    "- metadata.read(path): keep",
                    "- metadata.readRaw(path, rawOnly): drop",
                ].join("\n"),
                annotations: { readOnlyHint: true, openWorldHint: false },
                inputSchema: {
                    type: "object",
                    properties: {
                        action: { type: "string", enum: ["metadata.read", "metadata.readRaw"] },
                        path: { type: "string", description: "Shared path" },
                        rawOnly: { type: "boolean", description: "Only used by metadata.readRaw" },
                    },
                    required: ["action"],
                },
                actions: {
                    "metadata.read": {
                        inputSchema: {
                            type: "object",
                            properties: { path: { type: "string" } },
                            required: ["path"],
                        },
                    },
                    "metadata.readRaw": {
                        inputSchema: {
                            type: "object",
                            properties: {
                                path: { type: "string" },
                                rawOnly: { type: "boolean" },
                            },
                            required: ["path"],
                        },
                    },
                },
            },
            {
                name: "fb2k_dev_only_synthetic",
                description: "Only dev actions.\n- metadata.identity(path): drop",
                annotations: { readOnlyHint: true, openWorldHint: false },
                inputSchema: {
                    type: "object",
                    properties: {
                        action: { type: "string", enum: ["metadata.identity"] },
                        path: { type: "string" },
                    },
                    required: ["action"],
                },
                actions: {
                    "metadata.identity": {
                        inputSchema: {
                            type: "object",
                            properties: { path: { type: "string" } },
                            required: ["path"],
                        },
                    },
                },
            },
        ];

        const filtered = filterToolsForProfile(syntheticTools, "user");
        expect(filtered.map((t) => t.name)).toEqual(["fb2k_mixed_synthetic"]);
        expect(Object.keys(filtered[0].inputSchema.properties)).toEqual(["action", "path"]);
        expect(filtered[0].inputSchema.properties).not.toHaveProperty("rawOnly");
        expect(() => buildToolInputSchema(filtered[0].inputSchema)).not.toThrow();
    });
});

describe("tools/list and callTool across profiles", () => {
    it("user profile omits page tools and exposes only 7 actions on fb2k_track_read", async () => {
        const warn = vi.fn();
        const h = await createProfileHarness({ profile: "user", warn });
        try {
            const { tools } = await h.client.listTools();
            const names = tools.map((t) => t.name);
            expect(names).not.toContain(PAGE_INSPECT);
            expect(names).not.toContain(PAGE_EVALUATE);
            expect(names).toContain("fb2k_lyrics");
            expect(names).toHaveLength(11);

            const trackRead = tools.find((t) => t.name === "fb2k_track_read");
            const actionEnum = (trackRead?.inputSchema.properties?.action as { enum?: string[] })?.enum;
            expect(actionEnum).toHaveLength(7);
            expect(actionEnum).not.toContain("metadata.readRaw");
            expect(actionEnum).not.toContain("metadata.identity");
            expect(trackRead?.description).not.toContain("- metadata.readRaw");
            expect(trackRead?.description).not.toContain("- metadata.identity");

            const playlistSelect = tools.find((t) => t.name === "fb2k_playlist_select");
            const selectEnum = (playlistSelect?.inputSchema.properties?.action as { enum?: string[] })?.enum;
            expect(selectEnum).toEqual([
                "playlist.setActive",
                "playlist.selectAll",
                "playlist.setFocusedTrack",
            ]);
            expect(playlistSelect?.inputSchema.properties).not.toHaveProperty("indices");
            expect(playlistSelect?.inputSchema.properties).not.toHaveProperty("clearOthers");
            expect(playlistSelect?.description).not.toContain("- playlist.setSelection");
            expect(playlistSelect?.description).not.toContain("- playlist.deselectAll");
            expect(warn).not.toHaveBeenCalled();
        } finally {
            await h.close();
        }
    });

    it("user profile warns and ignores FB2K_ENABLE_EVAL=1", async () => {
        const warn = vi.fn();
        const h = await createProfileHarness({ profile: "user", enableEval: true, warn });
        try {
            const { tools } = await h.client.listTools();
            const names = tools.map((t) => t.name);
            expect(names).not.toContain(PAGE_INSPECT);
            expect(names).not.toContain(PAGE_EVALUATE);
            expect(warn).toHaveBeenCalledWith(
                expect.stringMatching(/FB2K_ENABLE_EVAL/),
                { profile: "user" }
            );
        } finally {
            await h.close();
        }
    });

    it("user profile + readOnly leaves exactly the 4 read-only bridge tools and no page tools", async () => {
        const h = await createProfileHarness({ profile: "user", readOnly: true });
        try {
            const { tools } = await h.client.listTools();
            expect(tools.map((t) => t.name)).toEqual([
                "fb2k_playback_read",
                "fb2k_playlist_read",
                "fb2k_library_read",
                "fb2k_track_read",
            ]);
            const trackRead = tools.find((t) => t.name === "fb2k_track_read");
            const actionEnum = (trackRead?.inputSchema.properties?.action as { enum?: string[] })?.enum;
            expect(actionEnum).toHaveLength(7);
        } finally {
            await h.close();
        }
    });

    it("dev profile includes page tools (and evaluate when enabled) plus all 100 bridge actions", async () => {
        const h = await createProfileHarness({ profile: "dev", enableEval: true });
        try {
            const { tools } = await h.client.listTools();
            const names = tools.map((t) => t.name);
            expect(names).toContain(PAGE_INSPECT);
            expect(names).toContain(PAGE_EVALUATE);
            expect(names).toContain("fb2k_lyrics");
            expect(names).toHaveLength(13);

            const bridgeActionTotal = tools
                .filter((t) => t.name !== PAGE_INSPECT && t.name !== PAGE_EVALUATE)
                .reduce((sum, t) => {
                    const values = (t.inputSchema.properties?.action as { enum?: string[] })?.enum ?? [];
                    return sum + values.length;
                }, 0);
            expect(bridgeActionTotal).toBe(100);

            const trackRead = tools.find((t) => t.name === "fb2k_track_read");
            const actionEnum = (trackRead?.inputSchema.properties?.action as { enum?: string[] })?.enum;
            expect(actionEnum).toHaveLength(9);
            expect(actionEnum).toContain("metadata.readRaw");
            expect(actionEnum).toContain("metadata.identity");

            const playlistSelect = tools.find((t) => t.name === "fb2k_playlist_select");
            const selectEnum = (playlistSelect?.inputSchema.properties?.action as { enum?: string[] })?.enum;
            expect(selectEnum).toEqual([
                "playlist.setActive",
                "playlist.setSelection",
                "playlist.selectAll",
                "playlist.deselectAll",
                "playlist.setFocusedTrack",
            ]);
        } finally {
            await h.close();
        }
    });

    it("dev profile without enableEval registers fb2k_page_inspect only (no evaluate)", async () => {
        const h = await createProfileHarness({ profile: "dev", enableEval: false });
        try {
            const { tools } = await h.client.listTools();
            const names = tools.map((t) => t.name);
            expect(names).toContain(PAGE_INSPECT);
            expect(names).not.toContain(PAGE_EVALUATE);
        } finally {
            await h.close();
        }
    });

    it("directly calling a pruned action in user profile errors and never reaches the bridge", async () => {
        const h = await createProfileHarness({ profile: "user" });
        try {
            for (const api of ["metadata.readRaw", "metadata.identity"]) {
                const result = await h.client.callTool({
                    name: "fb2k_track_read",
                    arguments: { action: api, path: "D:\\Music\\track.flac" },
                });
                expect(result.isError, api).toBe(true);
                expect(text(result), api).toMatch(/invalid|expected|action|no action/i);
            }
            for (const [api, args] of [
                ["playlist.setSelection", { action: "playlist.setSelection", indices: [0] }],
                ["playlist.deselectAll", { action: "playlist.deselectAll" }],
            ] as const) {
                const result = await h.client.callTool({
                    name: "fb2k_playlist_select",
                    arguments: args,
                });
                expect(result.isError, api).toBe(true);
                expect(text(result), api).toMatch(/invalid|expected|action|no action/i);
            }
            expect(h.bridge.call).not.toHaveBeenCalled();

            // Direct invocation of createActionToolHandler on the pruned tool also fails closed.
            const prunedTools = filterToolsForProfile(bridgeTools, "user");
            const prunedTrackRead = prunedTools.find((t) => t.name === "fb2k_track_read")!;
            const handler = createActionToolHandler(h.bridge, prunedTrackRead);
            for (const api of ["metadata.readRaw", "metadata.identity"]) {
                const direct = await handler({ action: api, path: "D:\\Music\\track.flac" });
                expect(direct.isError, api).toBe(true);
                expect((direct.content[0] as { text?: string }).text, api).toContain(`has no action "${api}"`);
            }
            const prunedPlaylistSelect = prunedTools.find((t) => t.name === "fb2k_playlist_select")!;
            const selectHandler = createActionToolHandler(h.bridge, prunedPlaylistSelect);
            for (const api of ["playlist.setSelection", "playlist.deselectAll"]) {
                const direct = await selectHandler({ action: api });
                expect(direct.isError, api).toBe(true);
                expect((direct.content[0] as { text?: string }).text, api).toContain(`has no action "${api}"`);
            }
            expect(h.bridge.call).not.toHaveBeenCalled();
        } finally {
            await h.close();
        }
    });
});
