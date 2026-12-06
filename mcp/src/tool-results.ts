/**
 * Result formatting helpers for bridge and page tools (text, errors, JSON, and images)
 * with output size clamping.
 */

import type { CallToolResult } from "@modelcontextprotocol/sdk/types.js";

/** Default maximum response length in characters (roughly 25,000 tokens). */
export const DEFAULT_MAX_RESPONSE_CHARS = 100_000;

/** Default maximum decoded image size in bytes (3.75 MiB, base64-encoded to ~5 MiB). */
export const DEFAULT_MAX_IMAGE_BYTES = 3_932_160;

/** Size thresholds applied to tool execution results. */
export interface ResultLimits {
    /** Maximum character count for text results before truncation. */
    maxResponseChars?: number;
    /** Maximum decoded byte size for images before omission. */
    maxImageBytes?: number;
}

// MIME types supported by common MCP image viewers; others are omitted from the result.
const IMAGE_TYPES = new Set(["image/png", "image/jpeg", "image/gif", "image/webp"]);

// Common collection array keys used by bridge responses, used to tie-break equal-size alias arrays.
const COLLECTION_ARRAY_KEYS = [
    "tracks",
    "items",
    "values",
    "albums",
    "genres",
    "playlists",
    "results",
    "rows",
    "entries",
    "files",
    "directories",
    "nodes",
    "children",
    "columns",
    "commands",
    "locks",
] as const;

/**
 * Formats a plain text result. Strings exceeding `maxChars` are truncated
 * with an explanatory note indicating the original length and paging suggestions.
 */
export function textResult(text: string, maxChars = DEFAULT_MAX_RESPONSE_CHARS): CallToolResult {
    return { content: [{ type: "text", text: cut(text, maxChars) }] };
}

function cut(text: string, maxChars: number): string {
    if (text.length <= maxChars) return text;
    const note =
        `\n[Truncated: the result has ${text.length} characters and this server returns at most ${maxChars}. ` +
        "Ask for less, for example a smaller page (offset/limit, start/count) or fewer fields.]";
    return text.slice(0, maxChars) + note;
}

/** Formats an error result, returned to the model with `isError: true` for corrective action. */
export function errorResult(text: string): CallToolResult {
    return { content: [{ type: "text", text }], isError: true };
}

/**
 * Formats data as compact JSON text, mapping `undefined` to `null`.
 *
 * When serialized output exceeds `maxChars`, applies structured JSON-safe
 * truncation rather than slicing raw text, so the returned string is always
 * valid JSON.
 */
export function jsonResult(data: unknown, maxChars = DEFAULT_MAX_RESPONSE_CHARS): CallToolResult {
    return { content: [{ type: "text", text: serializeJsonBounded(data, maxChars) }] };
}

/**
 * Serializes `data` as compact JSON within `maxChars` without ever producing
 * invalid JSON. Unchanged byte-for-byte when already within `maxChars`.
 */
function serializeJsonBounded(data: unknown, maxChars: number): string {
    const value = data === undefined ? null : data;
    const raw = JSON.stringify(value) ?? "null";
    if (raw.length <= maxChars) return raw;

    const baseOffset = extractBaseOffset(value);

    if (isRecord(value)) {
        const selection = selectPrimaryArray(value);
        if (selection) {
            const targetKeys = [selection.primaryKey, ...selection.aliasKeys];
            const fitted = binarySearchObjectArray(value, targetKeys, selection.array, baseOffset, maxChars);
            if (fitted !== undefined) return fitted;
        }
    } else if (Array.isArray(value) && value.length > 0) {
        const fitted = binarySearchBareArray(value, maxChars);
        if (fitted !== undefined) return fitted;
    }

    return buildOverflowEnvelope(raw.length, maxChars, baseOffset);
}

function extractBaseOffset(value: unknown): number {
    if (!isRecord(value)) return 0;
    if (typeof value.offset === "number" && Number.isFinite(value.offset) && value.offset >= 0) {
        return Math.floor(value.offset);
    }
    if (typeof value.start === "number" && Number.isFinite(value.start) && value.start >= 0) {
        return Math.floor(value.start);
    }
    return 0;
}

interface ArraySelection {
    primaryKey: string;
    aliasKeys: string[];
    array: unknown[];
}

function selectPrimaryArray(record: Record<string, unknown>): ArraySelection | undefined {
    const candidates: Array<{ key: string; array: unknown[]; json: string; knownRank: number }> = [];
    for (const [key, val] of Object.entries(record)) {
        if (!Array.isArray(val) || val.length === 0) continue;
        const knownIndex = (COLLECTION_ARRAY_KEYS as readonly string[]).indexOf(key);
        candidates.push({
            key,
            array: val,
            json: JSON.stringify(val),
            knownRank: knownIndex === -1 ? Number.MAX_SAFE_INTEGER : knownIndex,
        });
    }
    if (candidates.length === 0) return undefined;

    // Pick the largest serialized array first; tie-break by known collection key priority.
    candidates.sort((a, b) => {
        if (b.json.length !== a.json.length) return b.json.length - a.json.length;
        return a.knownRank - b.knownRank;
    });

    const primary = candidates[0];
    const aliasKeys: string[] = [];
    for (let i = 1; i < candidates.length; i++) {
        const other = candidates[i];
        if (other.array.length === primary.array.length && other.json === primary.json) {
            aliasKeys.push(other.key);
        }
    }
    return { primaryKey: primary.key, aliasKeys, array: primary.array };
}

function binarySearchObjectArray(
    record: Record<string, unknown>,
    targetKeys: readonly string[],
    array: readonly unknown[],
    baseOffset: number,
    maxChars: number
): string | undefined {
    const build = (count: number): string => {
        const clone: Record<string, unknown> = { ...record };
        const sliced = array.slice(0, count);
        for (const key of targetKeys) {
            clone[key] = sliced;
        }
        clone.truncated = true;
        clone.nextOffset = baseOffset + count;
        if ("hasMore" in clone) {
            clone.hasMore = true;
        }
        return JSON.stringify(clone);
    };

    let lo = 1;
    let hi = array.length - 1;
    let best: string | undefined;

    while (lo <= hi) {
        const mid = (lo + hi) >>> 1;
        const candidate = build(mid);
        if (candidate.length <= maxChars) {
            best = candidate;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

function binarySearchBareArray(array: readonly unknown[], maxChars: number): string | undefined {
    const build = (count: number): string =>
        JSON.stringify({
            success: true,
            truncated: true,
            items: array.slice(0, count),
            nextOffset: count,
        });

    let lo = 1;
    let hi = array.length - 1;
    let best: string | undefined;

    while (lo <= hi) {
        const mid = (lo + hi) >>> 1;
        const candidate = build(mid);
        if (candidate.length <= maxChars) {
            best = candidate;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

function buildOverflowEnvelope(originalChars: number, maxChars: number, nextOffset: number): string {
    const fullNote =
        `Result exceeded ${maxChars} characters (original ${originalChars} chars). ` +
        "Request a smaller page (offset/limit, start/count) or fewer fields.";
    const full = JSON.stringify({
        success: true,
        truncated: true,
        note: fullNote,
        items: [],
        nextOffset,
    });
    if (full.length <= maxChars) return full;

    const emptyNoteEnvelope = JSON.stringify({
        success: true,
        truncated: true,
        note: "",
        items: [],
        nextOffset,
    });
    const noteBudget = maxChars - emptyNoteEnvelope.length;
    if (noteBudget >= 9) {
        const shortNote =
            noteBudget >= 12 ? `${fullNote.slice(0, noteBudget - 3)}...` : "truncated";
        const fitted = JSON.stringify({
            success: true,
            truncated: true,
            note: shortNote,
            items: [],
            nextOffset,
        });
        if (fitted.length <= maxChars) return fitted;
    }

    const compactCandidates = [
        JSON.stringify({ success: true, truncated: true, items: [], nextOffset }),
        JSON.stringify({ truncated: true, note: "truncated" }),
        JSON.stringify({ truncated: true, nextOffset }),
        JSON.stringify({ truncated: true }),
    ];
    for (const candidate of compactCandidates) {
        if (candidate.length <= maxChars) return candidate;
    }

    return '{"truncated":true}';
}

/**
 * Formats a result containing an embedded image URL in `field`.
 *
 * If `field` contains a valid `data:<mime>;base64,` URL within supported formats
 * (PNG, JPEG, GIF, WebP) and size limits, the image is extracted into an MCP image
 * block, and remaining fields are returned as compact JSON text.
 *
 * If `field` is missing or invalid, the entire object is returned as JSON text.
 * If the image exceeds `maxImageBytes` or uses an unsupported format, the image
 * is omitted with an explanatory note appended to the JSON text.
 */
export function pictureResult(data: unknown, field: string, limits: ResultLimits = {}): CallToolResult {
    const maxChars = limits.maxResponseChars ?? DEFAULT_MAX_RESPONSE_CHARS;
    const value = isRecord(data) ? data[field] : undefined;
    const picture = typeof value === "string" ? parseDataUrl(value) : undefined;
    if (!isRecord(data) || !picture) return jsonResult(data, maxChars);

    const rest = Object.fromEntries(Object.entries(data).filter(([key]) => key !== field));
    const maxBytes = limits.maxImageBytes ?? DEFAULT_MAX_IMAGE_BYTES;
    let skipped: string | undefined;
    if (!IMAGE_TYPES.has(picture.mimeType)) {
        skipped = `it is ${picture.mimeType}, and this server attaches only PNG, JPEG, GIF and WebP pictures`;
    } else if (picture.bytes > maxBytes) {
        skipped = `it has ${picture.bytes} bytes, more than the ${maxBytes} this server attaches (FB2K_MAX_IMAGE_BYTES)`;
    }
    if (skipped) return textResult(`${JSON.stringify(rest)}\n[Picture not attached: ${skipped}.]`, maxChars);
    return {
        content: [
            { type: "text", text: serializeJsonBounded(rest, maxChars) },
            { type: "image", data: picture.data, mimeType: picture.mimeType },
        ],
    };
}

/** Extracts an error message from a thrown value. */
export function errorMessage(err: unknown): string {
    return err instanceof Error ? err.message : String(err);
}

function isRecord(value: unknown): value is Record<string, unknown> {
    return value !== null && typeof value === "object" && !Array.isArray(value);
}

/**
 * Parses a base64 data URL into its MIME type, payload, and decoded byte count.
 * Returns `undefined` if the format or base64 payload is invalid.
 */
function parseDataUrl(value: string): { mimeType: string; data: string; bytes: number } | undefined {
    const header = /^data:([\w.+-]+\/[\w.+-]+);base64,/i.exec(value.slice(0, 128));
    if (!header) return undefined;
    const data = value.slice(header[0].length);
    if (data.length % 4 !== 0 || !/^[A-Za-z0-9+/]*={0,2}$/.test(data)) return undefined;
    const padding = data.endsWith("==") ? 2 : data.endsWith("=") ? 1 : 0;
    return { mimeType: header[1].toLowerCase(), data, bytes: (data.length / 4) * 3 - padding };
}
