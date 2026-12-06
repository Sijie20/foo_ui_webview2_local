import type { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import type { Transport } from "@modelcontextprotocol/sdk/shared/transport.js";
import type { CallToolResult } from "@modelcontextprotocol/sdk/types.js";
import type { z } from "zod";

import {
    createBridgeToolHandler,
    type BridgeExecutor,
} from "./bridge-executor.js";
import { getValidRequestId } from "./guarded-stdio-transport.js";
import { logger } from "./logger.js";
import { registerPageTools, type PageAccess } from "./page-tools.js";
import { withRateLimit, type CallRateLimiter } from "./rate-limit.js";
import { errorResult, type ResultLimits } from "./tool-results.js";
import {
    buildToolInputSchema,
    findUnsafeObjectStructureIssue,
} from "./tool-schema.js";
import type { InputSchema, SchemaProperty, ToolDefinition } from "./types.js";
import {
    createGuardedWriteHandler,
    isGuardedWriteMethod,
    isLyricsPathScopedMethod,
    resolveAllowOutsideMediaLibrary,
    type WriteGuardOptions,
} from "./write-guard.js";

/** Tool exposure profile controlled by `FB2K_TOOL_PROFILE`. */
export type ToolProfile = "user" | "dev";

/** Bridge actions exposed only in the `dev` profile and pruned from `user`. */
export const DEV_ONLY_ACTIONS: ReadonlySet<string> = new Set([
    "metadata.readRaw",
    "metadata.identity",
    "playlist.setSelection",
    "playlist.deselectAll",
]);

/**
 * Resolves `FB2K_TOOL_PROFILE`, failing closed to `"user"` on unrecognized values.
 */
export function resolveToolProfile(
    raw: string | undefined,
    warn: (msg: string, data?: Record<string, unknown>) => void = logger.warn
): ToolProfile {
    if (raw === undefined || raw === "" || raw === "user") return "user";
    if (raw === "dev") return "dev";
    warn("ignoring FB2K_TOOL_PROFILE: expected 'user' or 'dev', falling back to 'user'", { value: raw });
    return "user";
}

/**
 * Filters bridge tool definitions for the selected profile.
 *
 * In `"dev"` mode, returns `tools` unchanged.
 * In `"user"` mode, removes {@link DEV_ONLY_ACTIONS} consistently from each tool's
 * `actions` map, `inputSchema.properties.action.enum`, `inputSchema.properties`
 * (dropping orphaned parameters), `inputSchema.required`, and action bullet lines
 * in `description`. Tools left with zero actions are omitted.
 */
export function filterToolsForProfile(
    tools: readonly ToolDefinition[],
    profile: ToolProfile
): readonly ToolDefinition[] {
    if (profile === "dev") return tools;

    const filtered: ToolDefinition[] = [];
    for (const tool of tools) {
        const removed = new Set(
            Object.keys(tool.actions).filter((api) => DEV_ONLY_ACTIONS.has(api))
        );
        if (removed.size === 0) {
            filtered.push(tool);
            continue;
        }

        const remainingEntries = Object.entries(tool.actions).filter(([api]) => !removed.has(api));
        if (remainingEntries.length === 0) continue;

        const remainingActions = Object.fromEntries(remainingEntries);
        const remainingNames = remainingEntries.map(([api]) => api);

        const usedParams = new Set<string>(["action"]);
        for (const [, action] of remainingEntries) {
            for (const key of Object.keys(action.inputSchema.properties)) {
                usedParams.add(key);
            }
        }

        const properties: Record<string, SchemaProperty> = {};
        for (const [key, prop] of Object.entries(tool.inputSchema.properties)) {
            if (!usedParams.has(key)) continue;
            if (key === "action" && prop.type === "string") {
                const filteredEnum = prop.enum
                    ? prop.enum.filter((value) => !removed.has(value))
                    : remainingNames;
                properties[key] = { ...prop, enum: filteredEnum };
            } else {
                properties[key] = prop;
            }
        }

        const required = tool.inputSchema.required?.filter((key) => Object.hasOwn(properties, key));
        const inputSchema: InputSchema = {
            type: tool.inputSchema.type,
            properties,
            ...(required && required.length > 0 ? { required } : {}),
        };

        filtered.push({
            ...tool,
            description: pruneDescriptionActionLines(tool.description, removed),
            inputSchema,
            actions: remainingActions,
        });
    }
    return filtered;
}

function pruneDescriptionActionLines(description: string, removed: ReadonlySet<string>): string {
    return description
        .split("\n")
        .filter((line) => {
            const match = /^- ([^\s(:]+)/.exec(line);
            return !(match && removed.has(match[1]));
        })
        .join("\n");
}

/** Execution limits and write-guard overrides for bridge action handlers. */
export interface ActionToolHandlerOptions extends ResultLimits {
    /** Tool exposure profile; injects profile-scoped defaults (`"user"` -> `false`, `"dev"` -> `true`) for `allowHydration` and lyrics `allowOutsideMediaLibrary`. */
    profile?: ToolProfile;
    /** Optional overrides for guarded metadata write polling and clock behavior. */
    writeGuard?: WriteGuardOptions;
}

/** Registration options and result size limits for bridge tools. */
export interface BridgeToolOptions extends ActionToolHandlerOptions {
    /** When true, registers only tools whose actions do not modify state (`readOnlyHint: true`). */
    readOnly?: boolean;
    /** Rate limiter applied to tool executions; omitted if calls are unthrottled. */
    limiter?: CallRateLimiter;
}

/** Combined registration options for bridge and page tools on an MCP server. */
export interface ServerToolOptions extends BridgeToolOptions {
    /** Active tool profile (`"user"` omits page tools and dev-only bridge actions). */
    profile: ToolProfile;
    /** Enables `fb2k_page_evaluate` in `"dev"` profile when not read-only; warned and ignored in `"user"` profile. */
    enableEval?: boolean;
    /** Warning sink for ignored incompatible options (defaults to `logger.warn`). */
    warn?: (msg: string, data?: Record<string, unknown>) => void;
}

/**
 * Registers bridge tools with the MCP server using their aggregated schemas and annotations.
 *
 * @param server - MCP server instance exposing the tools.
 * @param bridge - Bridge executor used by tool handlers.
 * @param tools - Declarative tool definitions to register.
 * @param options - Tool registration and rate limiting options.
 * @returns Array of registered tool names.
 * @throws When a tool or action schema is malformed.
 */
export function registerBridgeTools(
    server: McpServer,
    bridge: Pick<BridgeExecutor, "call">,
    tools: readonly ToolDefinition[],
    options: BridgeToolOptions = {}
): string[] {
    const profile = options.profile ?? "dev";
    const scopedTools = filterToolsForProfile(tools, profile);
    const registered: string[] = [];
    for (const tool of scopedTools) {
        if (options.readOnly && !tool.annotations.readOnlyHint) continue;
        server.registerTool(tool.name, {
            description: tool.description,
            inputSchema: buildToolInputSchema(tool.inputSchema),
            annotations: tool.annotations,
        }, withRateLimit(options.limiter, createActionToolHandler(bridge, tool, { ...options, profile })));
        registered.push(tool.name);
    }
    return registered;
}

/**
 * Registers both bridge tools and profile-gated page tools on the MCP server.
 */
export function registerServerTools(
    server: McpServer,
    bridge: Pick<BridgeExecutor, "call"> & PageAccess,
    tools: readonly ToolDefinition[],
    options: ServerToolOptions
): string[] {
    const warn = options.warn ?? logger.warn;
    if (options.profile === "user" && options.enableEval) {
        warn("ignoring FB2K_ENABLE_EVAL in user profile", { profile: options.profile });
    }
    return [
        ...registerBridgeTools(server, bridge, tools, options),
        ...(options.profile === "dev"
            ? registerPageTools(server, bridge, {
                readOnly: options.readOnly,
                enableEval: options.enableEval,
                maxResponseChars: options.maxResponseChars,
                limiter: options.limiter,
            })
            : []),
    ];
}

/**
 * Creates the dispatch handler for a multi-action bridge tool.
 *
 * Resolves the target host method from the `action` argument and validates
 * remaining arguments against the method's specific input schema.
 * If validation fails or the action is unknown, returns a descriptive error result.
 * Otherwise, forwards the validated parameters to the bridge method.
 *
 * @throws When an action schema is malformed.
 */
export function createActionToolHandler(
    bridge: Pick<BridgeExecutor, "call">,
    tool: ToolDefinition,
    options: ActionToolHandlerOptions = {}
): (args: Record<string, unknown>) => Promise<CallToolResult> {
    const actionProfile: ToolProfile = options.profile ?? "user";
    const actions = new Map(Object.entries(tool.actions).map(([method, action]) => {
        const baseCall = isGuardedWriteMethod(method)
            ? createGuardedWriteHandler(bridge, method, {
                maxResponseChars: options.maxResponseChars,
                ...(options.profile ? { profile: options.profile } : {}),
                ...options.writeGuard,
            })
            : createBridgeToolHandler(bridge, method, {
                maxResponseChars: options.maxResponseChars,
                maxImageBytes: options.maxImageBytes,
                image: action.image,
            });
        const call = !isGuardedWriteMethod(method) && isLyricsPathScopedMethod(method)
            ? (params: Record<string, unknown>) => baseCall({
                ...params,
                allowOutsideMediaLibrary: resolveAllowOutsideMediaLibrary(params, actionProfile),
            })
            : baseCall;
        return [method, {
            schema: buildToolInputSchema(action.inputSchema),
            call,
            takes: describeParams(action.inputSchema),
        }];
    }));
    return async (args) => {
        const { action, ...params } = args;
        const entry = typeof action === "string" ? actions.get(action) : undefined;
        if (!entry) {
            return errorResult(
                `${tool.name} has no action ${JSON.stringify(action)}. Pass one of: ${[...actions.keys()].join(", ")}.`
            );
        }
        const parsed = entry.schema.safeParse(params);
        if (!parsed.success) {
            return errorResult(`Invalid arguments for ${action as string}: ${formatIssues(parsed.error)}. It takes ${entry.takes}.`);
        }
        return entry.call(parsed.data);
    };
}

/** Formats action parameter names for error messages, marking required fields. */
function describeParams(schema: InputSchema): string {
    const required = new Set(schema.required ?? []);
    const keys = Object.keys(schema.properties);
    if (!keys.length) return "no parameters";
    return keys.map((k) => (required.has(k) ? `\`${k}\` (required)` : `\`${k}\``)).join(", ");
}

/** Formats Zod validation issues into a single descriptive string: location followed by issue. */
function formatIssues(error: z.ZodError): string {
    return error.issues
        .map((issue) => {
            const where = issue.path.map(String).join(".");
            // Format missing required fields plainly rather than as generic undefined type mismatches.
            if (where && issue.code === "invalid_type" && /received undefined$/.test(issue.message)) {
                return `\`${where}\` is required`;
            }
            return where ? `${where}: ${issue.message}` : issue.message;
        })
        .join("; ");
}

/**
 * Guards inbound MCP messages before SDK record parsing normalizes prototype-polluting keys.
 *
 * @param transport - Server-side transport owned by the MCP server.
 * @returns A transport proxy that rejects unsafe JSON-RPC payloads.
 */
export function guardBridgeTransport(transport: Transport): Transport {
    return new BridgeTransportGuard(transport);
}

class BridgeTransportGuard implements Transport {
    constructor(private readonly inner: Transport) {}

    get sessionId(): string | undefined {
        return this.inner.sessionId;
    }

    get onclose(): Transport["onclose"] {
        return this.inner.onclose;
    }

    set onclose(handler: Transport["onclose"]) {
        this.inner.onclose = handler;
    }

    get onerror(): Transport["onerror"] {
        return this.inner.onerror;
    }

    set onerror(handler: Transport["onerror"]) {
        this.inner.onerror = handler;
    }

    get onmessage(): Transport["onmessage"] {
        return this.inner.onmessage;
    }

    set onmessage(handler: Transport["onmessage"]) {
        this.inner.onmessage = handler
            ? (message, extra) => {
                const issue = findUnsafeObjectStructureIssue(message, "message");
                if (!issue) {
                    handler(message, extra);
                    return;
                }
                const requestId = getValidRequestId(message);
                if (requestId !== undefined) {
                    void Promise.resolve().then(() => this.inner.send({
                            jsonrpc: "2.0",
                            id: requestId,
                            error: {
                                code: -32602,
                                message: `Invalid JSON-RPC value: ${issue}`,
                            },
                        })).catch((error: unknown) => {
                        this.inner.onerror?.(
                            error instanceof Error ? error : new Error(String(error))
                        );
                    });
                    return;
                }
                this.inner.onerror?.(new Error(`Invalid JSON-RPC value: ${issue}`));
            }
            : undefined;
    }

    start(): Promise<void> {
        return this.inner.start();
    }

    send(...args: Parameters<Transport["send"]>): ReturnType<Transport["send"]> {
        return this.inner.send(...args);
    }

    close(): Promise<void> {
        return this.inner.close();
    }

    setProtocolVersion(version: string): void {
        this.inner.setProtocolVersion?.(version);
    }
}
