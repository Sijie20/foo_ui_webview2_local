/**
 * JSON-safe structured truncation and plain-text truncation tests for tool-results.ts.
 */

import { describe, expect, it } from "vitest";

import { jsonResult, pictureResult, textResult } from "../src/tool-results.js";

function firstText(result: ReturnType<typeof jsonResult>): string {
    const block = result.content[0];
    if (!block || block.type !== "text") {
        throw new Error("Expected first content block to be text");
    }
    return block.text;
}

describe("tool-results JSON-safe truncation", () => {
    it("leaves JSON output byte-for-byte identical when within maxResponseChars", () => {
        const samples = [
            undefined,
            null,
            42,
            "hello",
            [1, 2, 3],
            { success: true, tracks: [{ index: 0, title: "Song A" }], total: 1, offset: 0, hasMore: false },
        ];

        for (const sample of samples) {
            const expected = JSON.stringify(sample ?? null);
            expect(firstText(jsonResult(sample, 10_000))).toBe(expected);
        }
    });

    it("returns unmodified JSON when serialized length equals maxResponseChars exactly", () => {
        const payload = {
            success: true,
            items: [
                { id: 0, title: "Track 00", artist: "Artist A" },
                { id: 1, title: "Track 01", artist: "Artist B" },
            ],
            total: 2,
            offset: 0,
        };
        const exact = JSON.stringify(payload);
        const text = firstText(jsonResult(payload, exact.length));

        expect(text).toBe(exact);
        expect(JSON.parse(text)).toEqual(payload);
    });

    it("triggers structured truncation when serialized length exceeds maxResponseChars by 1 char", () => {
        const payload = {
            success: true,
            items: Array.from({ length: 6 }, (_, i) => ({
                id: i,
                title: `Track ${String(i).padStart(2, "0")}`,
                album: "Sample Album Name",
                artist: "Sample Artist Name",
            })),
            total: 6,
            offset: 0,
        };
        const raw = JSON.stringify(payload);
        const limit = raw.length - 1;
        const text = firstText(jsonResult(payload, limit));

        expect(text.length).toBeLessThanOrEqual(limit);
        expect(text).not.toContain("[Truncated:");

        const parsed = JSON.parse(text) as {
            success: boolean;
            items: Array<{ id: number }>;
            truncated: boolean;
            nextOffset: number;
            total: number;
        };
        expect(parsed.success).toBe(true);
        expect(parsed.truncated).toBe(true);
        expect(parsed.items.length).toBeGreaterThan(0);
        expect(parsed.items.length).toBeLessThan(payload.items.length);
        expect(parsed.nextOffset).toBe(parsed.items.length);
        expect(parsed.total).toBe(6);
    });

    it("regression: truncates search results at maxResponseChars=500 with valid JSON, reduced items, and accurate nextOffset", () => {
        const items = Array.from({ length: 20 }, (_, i) => ({
            index: i,
            path: `D:\\Music\\Artist\\Album\\track-${String(i).padStart(3, "0")}.flac`,
            title: `Track Title Number ${i}`,
            artist: "Test Artist",
            album: "Test Album",
        }));
        const payload = {
            success: true,
            items,
            total: 20,
            offset: 0,
            limit: 20,
            hasMore: false,
        };

        const text = firstText(jsonResult(payload, 500));
        expect(text.length).toBeLessThanOrEqual(500);

        const parsed = JSON.parse(text) as {
            success: boolean;
            items: typeof items;
            truncated: boolean;
            nextOffset: number;
            hasMore: boolean;
            total: number;
        };
        expect(parsed.success).toBe(true);
        expect(parsed.truncated).toBe(true);
        expect(parsed.hasMore).toBe(true);
        expect(parsed.items.length).toBeGreaterThan(0);
        expect(parsed.items.length).toBeLessThan(items.length);
        expect(parsed.items).toEqual(items.slice(0, parsed.items.length));
        expect(parsed.nextOffset).toBe(parsed.items.length);
        expect(parsed.total).toBe(20);
    });

    it("truncates tracks/values/albums arrays and respects non-zero offset and start", () => {
        const tracksPayload = {
            success: true,
            tracks: Array.from({ length: 15 }, (_, i) => ({
                index: 10 + i,
                title: `Track ${10 + i}`,
                path: `D:\\Music\\track-${10 + i}.flac`,
            })),
            total: 100,
            offset: 10,
            limit: 15,
            hasMore: true,
        };
        const tracksText = firstText(jsonResult(tracksPayload, 500));
        expect(tracksText.length).toBeLessThanOrEqual(500);
        const tracksParsed = JSON.parse(tracksText) as {
            tracks: unknown[];
            truncated: boolean;
            nextOffset: number;
        };
        expect(tracksParsed.truncated).toBe(true);
        expect(tracksParsed.tracks.length).toBeGreaterThan(0);
        expect(tracksParsed.tracks.length).toBeLessThan(15);
        expect(tracksParsed.nextOffset).toBe(10 + tracksParsed.tracks.length);

        const playlistPayload = {
            tracks: Array.from({ length: 15 }, (_, i) => ({
                index: 25 + i,
                title: `Playlist Track ${25 + i}`,
                artist: "Playlist Artist",
            })),
            start: 25,
            total: 500,
        };
        const playlistText = firstText(jsonResult(playlistPayload, 500));
        expect(playlistText.length).toBeLessThanOrEqual(500);
        const playlistParsed = JSON.parse(playlistText) as {
            tracks: unknown[];
            truncated: boolean;
            nextOffset: number;
        };
        expect(playlistParsed.truncated).toBe(true);
        expect(playlistParsed.nextOffset).toBe(25 + playlistParsed.tracks.length);

        for (const key of ["values", "albums"] as const) {
            const aggPayload = {
                success: true,
                [key]: Array.from({ length: 20 }, (_, i) => ({
                    value: `Entry ${i} with descriptive text`,
                    trackCount: i + 1,
                })),
                total: 20,
                truncated: false,
            };
            const aggText = firstText(jsonResult(aggPayload, 500));
            expect(aggText.length).toBeLessThanOrEqual(500);
            const aggParsed = JSON.parse(aggText) as Record<string, unknown>;
            const arr = aggParsed[key] as unknown[];
            expect(aggParsed.truncated).toBe(true);
            expect(arr.length).toBeGreaterThan(0);
            expect(arr.length).toBeLessThan(20);
            expect(aggParsed.nextOffset).toBe(arr.length);
        }
    });

    it("trims aliased duplicate arrays (e.g. tracks + items) in lockstep", () => {
        const rows = Array.from({ length: 15 }, (_, i) => ({
            index: i,
            title: `Aliased Track ${i}`,
            artist: "Same Artist",
        }));
        const payload = {
            success: true,
            tracks: rows,
            items: rows,
            total: rows.length,
        };

        const text = firstText(jsonResult(payload, 500));
        expect(text.length).toBeLessThanOrEqual(500);

        const parsed = JSON.parse(text) as {
            tracks: unknown[];
            items: unknown[];
            truncated: boolean;
            nextOffset: number;
        };
        expect(parsed.truncated).toBe(true);
        expect(parsed.tracks.length).toBeGreaterThan(0);
        expect(parsed.tracks.length).toBeLessThan(rows.length);
        expect(parsed.items).toEqual(parsed.tracks);
        expect(parsed.nextOffset).toBe(parsed.tracks.length);
    });

    it("returns a legal small envelope when a single item alone exceeds maxResponseChars", () => {
        const payload = {
            success: true,
            tracks: [
                {
                    index: 7,
                    title: "Giant Track",
                    lyrics: "L".repeat(1200),
                },
            ],
            total: 50,
            offset: 7,
            limit: 1,
        };

        const text = firstText(jsonResult(payload, 500));
        expect(text.length).toBeLessThanOrEqual(500);

        const parsed = JSON.parse(text) as {
            success: boolean;
            truncated: boolean;
            note: string;
            items: unknown[];
            nextOffset: number;
        };
        expect(parsed.success).toBe(true);
        expect(parsed.truncated).toBe(true);
        expect(typeof parsed.note).toBe("string");
        expect(parsed.note.length).toBeGreaterThan(0);
        expect(parsed.items).toEqual([]);
        expect(parsed.nextOffset).toBe(7);
    });

    it("handles bare top-level arrays and non-array huge payloads with valid JSON", () => {
        const bareArray = Array.from({ length: 20 }, (_, i) => ({
            id: i,
            name: `Bare element number ${i} padding text`,
        }));
        const bareText = firstText(jsonResult(bareArray, 500));
        expect(bareText.length).toBeLessThanOrEqual(500);
        const bareParsed = JSON.parse(bareText) as {
            success: boolean;
            truncated: boolean;
            items: unknown[];
            nextOffset: number;
        };
        expect(bareParsed.success).toBe(true);
        expect(bareParsed.truncated).toBe(true);
        expect(bareParsed.items.length).toBeGreaterThan(0);
        expect(bareParsed.items.length).toBeLessThan(20);
        expect(bareParsed.nextOffset).toBe(bareParsed.items.length);

        const hugeBlob = { ok: true, blob: "Z".repeat(1000) };
        for (const limit of [500, 120, 80, 50, 20, 5]) {
            const text = firstText(jsonResult(hugeBlob, limit));
            const parsed = JSON.parse(text) as { truncated: boolean };
            expect(parsed.truncated).toBe(true);
            if (limit >= 18) {
                expect(text.length).toBeLessThanOrEqual(limit);
            }
        }
    });

    it("keeps pictureResult metadata JSON valid when truncated while preserving the image block", () => {
        const png = "iVBORw0KGgo=";
        const res = pictureResult(
            { available: true, note: "x".repeat(600), dataUrl: `data:image/png;base64,${png}` },
            "dataUrl",
            { maxResponseChars: 250 }
        );
        expect(res.content).toHaveLength(2);
        const text = firstText(res);
        expect(text.length).toBeLessThanOrEqual(250);
        expect(JSON.parse(text)).toMatchObject({
            success: true,
            truncated: true,
            items: [],
            nextOffset: 0,
        });
        expect(res.content[1]).toEqual({ type: "image", data: png, mimeType: "image/png" });
    });

    it("preserves plain text truncation behavior for textResult (page tools)", () => {
        expect(firstText(textResult("hello world", 11))).toBe("hello world");

        const longDom = "html\n  body\n" + "div\n".repeat(40);
        const truncated = firstText(textResult(longDom, 30));
        expect(truncated.startsWith(longDom.slice(0, 30))).toBe(true);
        expect(truncated).toContain("[Truncated: the result has ");
    });
});
