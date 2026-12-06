# Metadata API

The `metadata` namespace provides methods to read, write, probe, and manage track tags, technical audio properties, and embedded album art.

## Addressing a track inside a container {#subsong-addressing}

A CUE sheet, ISO image, or multi-track container holds multiple tracks under a single file path. Read methods address individual tracks consistently:

- Append `|subsong:N` to the path (for example, `D:\album.cue|subsong:2`).
- Pass `cueIndex: N` alongside the base path. When both are provided, `cueIndex` takes precedence.

Track numbering follows foobar2000 conventions, which are **1-based for CUE sheets**: `|subsong:1` corresponds to the first track. A bare container path or `|subsong:0` addresses subsong 0, which does not exist in a CUE sheet and therefore fails with `Failed to get track info`. This reflects host container indexing rather than a malformed request.

Plain single-track audio files require no suffix; specifying `|subsong:0` is equivalent to omitting it.

## metadata

### metadata.cancelProbe

Cancels an active `metadata.probeBatchAsync` operation.

<!-- api-schema:begin metadata.cancelProbe -->
Stop a probe started by `metadata.probeBatchAsync`. The read in progress is interrupted, the paths not yet reached are never reported, and the run still ends with `metadata:probeComplete` carrying `cancelled: true`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `operationId` | `string` | Yes | Id from the `metadata.probeBatchAsync` receipt. Must not be empty. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `cancelled` | `boolean` | `true` when the probe was still running and has been told to stop; `false` when it had already finished or never existed, which are deliberately indistinguishable. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

`cancelled: false` indicates that the operation had already finished or never existed (the two cases are intentionally indistinguishable). A cancelled batch still concludes with a final `metadata:probeComplete` event carrying `cancelled: true`.

```js
const res = await fb2k.invoke('metadata.cancelProbe', { operationId });
if (res.success === false) throw new Error(res.error);
const { cancelled } = res;
```

### metadata.embedArtwork

<!-- api-schema:begin metadata.embedArtwork -->
Write a picture into a track's tags, into an image file next to it, or both. With one target the result describes that write; with both, each target's outcome is reported under `results` and the call fails with `OPERATION_FAILED` only when both failed.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path. The `embedded` target writes into this file, which needs a format the album art editor supports; the `file` target writes into its directory with a `\|subsong:N` suffix dropped, so every track of a CUE sheet shares one image. Must not be empty. |
| `imageData` | `string` | Yes | The image as plain Base64, without a Data URL header or a `base64:` marker. Characters outside the Base64 alphabet are skipped and decoding stops at the first `=`; input that decodes to no bytes fails with `INVALID_PARAMS`. Must not be empty. |
| `type` | `"front" \| "cover_front" \| "back" \| "cover_back" \| "disc" \| "icon" \| "artist"` | No | Picture type. Default: `"front"`. |
| `target` | `string[]` | No | Where to write: `embedded` (into the file's tags), `file` (an image next to the audio file, named after `type`, `cover` for the front picture, with the extension read from the image bytes), or `all` for both; several entries write to each. Omitted, it writes `embedded`. Any other value fails with `INVALID_PARAMS`. Must not be empty. |
| `filename` | `string` | No | File name for the `file` target, used as it is instead of the derived one (no extension is added); must be a plain name without separators or traversal. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The path as given. |
| `type` | `string` | The requested type, as given. |
| `size` | `integer` | Picture size in bytes after decoding; present for a single target. |
| `savedTo` | `string` | Full path of the image file written; present for a single `file` target. |
| `results` | `Record<string, any>` | With both targets: each target's own envelope (`{ success, path, type, size }`, plus `savedTo` for `file`, or `{ success: false, error, code }`) under `embedded` and `file`. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
await fb2k.invoke('metadata.embedArtwork', {
	path: 'C:\\Music\\song.flac',
	imageData: base64Jpeg,
});
```

### metadata.identity

<!-- api-schema:begin metadata.identity -->
Read the filesystem identity of a track's native media file under the media-read path policy. `NOT_FOUND` means the file or its containing path does not exist. Other failures to resolve, open or query the file use `OPERATION_FAILED`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path. A `\|subsong:N` suffix or a trailing `#N` can select a subsong. Must not be empty. |
| `cueIndex` | `integer` | No | Subsong index that wins over a suffix in `path`; negative values are ignored. At most `4294967295`. Default: `-1`. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The input path, including any suffix. |
| `canonicalPath` | `string` | The foobar2000 canonical path supplied to the host's handle creation. |
| `handlePath` | `string` | Actual path stored in the foobar2000 handle. |
| `subsong` | `integer` | Subsong index used to create the handle. Defaults to 0. |
| `volumeSerial` | `string` | Volume serial number as 16 upper-case hexadecimal digits. |
| `fileId` | `string` | The 128-bit file ID as 32 upper-case hexadecimal digits, in Windows identifier byte order. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

### metadata.probeBatchAsync

Starts a cancellable batch metadata probe; file operations run asynchronously on a worker thread.

<!-- api-schema:begin metadata.probeBatchAsync -->
Start a cancellable batch probe on a worker thread and return a receipt at once. The results arrive in batches on `metadata:probeProgress`, every 64 results or 100 ms, followed by one `metadata:probeComplete`. Each result says whether its info came from the cache or the disk, and a failure is classified as `not-found`, `unsupported-format` or `read-error`. Values and field names use the same UTF-8 handling as `metadata.read`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `paths` | `string[]` | Yes | Paths to probe, reported one result each, in this order. A `\|subsong:N` suffix selects a subsong; the `#N` spelling is not recognized, since it would split a file name that ends in `#<digits>`. Every path is checked before anything starts; one refused path fails the whole call with `PERMISSION_DENIED` and no `operationId`. Must not be empty. |
| `includeTags` | `boolean` | No | Attach the flat fields, as in `metadata.readByPath` without `path` and without the `TRACKNUMBER` taken from the file name, to each successful result; `false` reports technical info only. Default: `true`. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `operationId` | `string` | Id of the operation, starting with `probe_`. The events of the operation carry it, and `metadata.cancelProbe` takes it. |
| `totalCount` | `integer` | Number of paths accepted; the events report it as `total`. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

The return value is a dispatch receipt; batch results arrive via `metadata:probeProgress` and conclude with `metadata:probeComplete`. Each result reports `infoSource` (`cached` / `direct` / `none`); failed items carry `failure` (`not-found` / `unsupported-format` / `read-error`).

```js
const receipt = await fb2k.invoke('metadata.probeBatchAsync', { paths });
```

### metadata.read

<!-- api-schema:begin metadata.read -->
Read the tags and technical info of one track. The host reads its cached info and falls back to reading the file when that info cannot be had or has no title tag; a track that cannot be opened or read fails with `OPERATION_FAILED`. Invalid UTF-8 in values is replaced with U+FFFD; fields whose names are invalid UTF-8 are omitted, without changing the file.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path; a `\|subsong:N` suffix or a trailing `#N` selects a subsong. Must not be empty. |
| `cueIndex` | `integer` | No | Subsong index that wins over a suffix in `path`; negative values are ignored. Default: `-1`. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The path as given, suffix included. |
| `tags` | `Record<string, any>` | Every tag of the track, keyed by its name as the file spells it (case kept): a tag with one value is a string, one with several values a string array. |
| `info` | `TrackTechnicalInfo` | Technical info of the track. |
| `info.duration` | `number` | Length in seconds. |
| `info.bitrate` | `integer` | Bitrate in kbit/s as the decoder reports it; `0` when unknown. |
| `info.sampleRate` | `integer` | Sample rate in Hz; `0` when unknown. |
| `info.channels` | `integer` | Channel count; `0` when unknown. |
| `info.codec` | `string` | Codec name as the decoder reports it, such as `FLAC` or `MP3`; empty when unknown. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
const res = await fb2k.invoke('metadata.read', {
	path: 'C:\\Music\\song.flac',
});
if (res.success === false) throw new Error(res.error);
const { tags, info } = res;
```

See [Addressing a track inside a container](#subsong-addressing) for CUE sheets, ISO images, and other multi-track files.

### metadata.readBatch

<!-- api-schema:begin metadata.readBatch -->
Read the flat fields of several tracks, one row per path. A path that cannot be read gets a row with its own error and does not fail the call. The reads run on the main thread; prefer `metadata.probeBatchAsync` for many files. UTF-8 handling is the same as `metadata.read`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `paths` | `string[]` | Yes | Track paths, each resolved on its own; a `\|subsong:N` suffix or a trailing `#N` selects a subsong, and there is no batch-wide `cueIndex`. An empty list is an empty success. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `total` | `integer` | Number of paths received. |
| `successCount` | `integer` | Rows that were read. |
| `errorCount` | `integer` | Rows that failed. |
| `results` | `MetadataReadBatchItem[]` | One row per path, in request order. |
| `results[].path` | `string` | The path of this row, as given. |
| `results[].success` | `boolean` | Whether this row was read. |
| `results[].tags` | `Record<string, any>` | The flat fields of the track, as in `metadata.readByPath` but without `path` and without a `TRACKNUMBER` taken from the file name; present when `success` is `true`. |
| `results[].error` | `string` | Why this row failed, such as `Failed to get track info`; present when `success` is `false`. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
const res = await fb2k.invoke('metadata.readBatch', {
	paths: ['C:\\Music\\song.flac', 'D:\\album.cue|subsong:2'],
});
if (res.success === false) throw new Error(res.error);
const { results } = res;
```

Each entry is resolved independently, allowing batches to mix plain file paths and `container|subsong:N` references. There is no batch-wide `cueIndex` parameter; specify subsong indices directly in each path.

### metadata.readByPath

<!-- api-schema:begin metadata.readByPath -->
Read one track as a flat object: every tag and technical-info field becomes a top-level key under its upper-case name, beside `path`. The track is read the same way as by `metadata.read`, with the same failures and UTF-8 handling. Only ASCII letters in names are upper-cased.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path; a `\|subsong:N` suffix or a trailing `#N` selects a subsong. Must not be empty. |
| `cueIndex` | `integer` | No | Subsong index that wins over a suffix in `path`; negative values are ignored. Default: `-1`. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The path as given, suffix included. |
| `[each key]` | `any` | One tag or technical-info field of the track under its upper-case name. A tag with one value is a string and one with several values a string array; technical-info fields are strings. `DURATION` is always present: the length in seconds with three decimals, such as `215.400`. `FILESIZE` is the size in bytes and appears only when the host knows it, so a file the library has not indexed yet has none. `TRACKNUMBER`, when the file has no such tag, is taken from a leading number of up to three digits in the file name (`07 - Song.flac`, `(07) Song.flac`, `[07] Song.flac`) and is absent when there is none. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
const result = await fb2k.invoke('metadata.readByPath', {
	path: 'C:\\Music\\song.flac',
});
```

### metadata.readRaw

<!-- api-schema:begin metadata.readRaw -->
Read the tags and technical info of one track straight from the file, bypassing the host's cache; the result is that of `metadata.read` plus `source`. A file that cannot be read fails with `OPERATION_FAILED`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path; a `\|subsong:N` suffix or a trailing `#N` selects a subsong. Must not be empty. |
| `cueIndex` | `integer` | No | Subsong index that wins over a suffix in `path`; negative values are ignored. Default: `-1`. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The path as given, suffix included. |
| `tags` | `Record<string, any>` | Every tag of the track, as in `metadata.read`. |
| `info` | `TrackTechnicalInfo` | Technical info of the track. |
| `info.duration` | `number` | Length in seconds. |
| `info.bitrate` | `integer` | Bitrate in kbit/s as the decoder reports it; `0` when unknown. |
| `info.sampleRate` | `integer` | Sample rate in Hz; `0` when unknown. |
| `info.channels` | `integer` | Channel count; `0` when unknown. |
| `info.codec` | `string` | Codec name as the decoder reports it, such as `FLAC` or `MP3`; empty when unknown. |
| `source` | `string` | Always `file`: the tags were read from the file itself, not from the host's cache. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
const res = await fb2k.invoke('metadata.readRaw', {
	path: 'C:\\Music\\song.flac',
});
if (res.success === false) throw new Error(res.error);
const { tags } = res;
```

### metadata.removeEmbeddedArt

<!-- api-schema:begin metadata.removeEmbeddedArt -->
Remove embedded pictures from a file: one type, or every picture when `type` is omitted or `removeAll` is set. A format the album art editor does not support fails with `NOT_SUPPORTED`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path; the file needs a format the album art editor supports. Must not be empty. |
| `type` | `"front" \| "cover_front" \| "back" \| "cover_back" \| "disc" \| "icon" \| "artist"` | No | Picture type to remove; omitted, every picture is removed. |
| `removeAll` | `boolean` | No | Remove every picture whatever `type` says. Default: `false`. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The path as given. |
| `removedTypes` | `string[]` | What was removed: `["all"]` when every picture went in one step, otherwise the types removed one by one (`front`, `back`, `disc`, `icon`, `artist`), or the single requested `type` as given. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
await fb2k.invoke('metadata.removeEmbeddedArt', {
	path: 'C:\\Music\\song.flac',
	type: 'back',
});
```

### metadata.removeField

<!-- api-schema:begin metadata.removeField -->
Same as `metadata.removeTag`, under the name older callers use; its completion event says `removeTag` as well.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path; a `\|subsong:N` suffix or a trailing `#N` selects a subsong. Must not be empty. |
| `tags` | `string[]` | Yes | Tag names to remove; they are upper-cased. An empty list removes nothing and succeeds without dispatching. |
| `cueIndex` | `integer` | No | Subsong index that wins over a suffix in `path`; negative values are ignored. Default: `-1`. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The path as given. |
| `removedTags` | `string[]` | The tag names queued for removal, upper-cased, in the order given. |
| `removedCount` | `integer` | Number of names in `removedTags`. |
| `dispatched` | `boolean` | `true` when the removal was dispatched; absent for an empty `tags`. |
| `subsong` | `integer` | Subsong the removal targets; present when dispatched. |
| `note` | `string` | A reminder that the outcome arrives as `metadata:writeComplete`; present when dispatched. |
| `requestId` | `integer` | Process-wide request ID. Returned even when `tags` is empty. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
await fb2k.invoke('metadata.removeField', {
	path: 'C:\\Music\\song.flac',
	tags: ['COMMENT'],
});
```

### metadata.removeTag

<!-- api-schema:begin metadata.removeTag -->
Queue the removal of tags from one track and return at once. The outcome arrives as `metadata:writeComplete` with `operation: "removeTag"`, broadcast to every window. A WAV file that would hold non-ASCII tag text after the removal is refused as in `metadata.write`. A conflicting file lock fails with `WRITE_LOCKED` and a `holder`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path; a `\|subsong:N` suffix or a trailing `#N` selects a subsong. Must not be empty. |
| `tags` | `string[]` | Yes | Tag names to remove; they are upper-cased. An empty list removes nothing and succeeds without dispatching. |
| `cueIndex` | `integer` | No | Subsong index that wins over a suffix in `path`; negative values are ignored. Default: `-1`. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The path as given. |
| `removedTags` | `string[]` | The tag names queued for removal, upper-cased, in the order given. |
| `removedCount` | `integer` | Number of names in `removedTags`. |
| `dispatched` | `boolean` | `true` when the removal was dispatched; absent for an empty `tags`. |
| `subsong` | `integer` | Subsong the removal targets; present when dispatched. |
| `note` | `string` | A reminder that the outcome arrives as `metadata:writeComplete`; present when dispatched. |
| `requestId` | `integer` | Process-wide request ID. Returned even when `tags` is empty. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
await fb2k.invoke('metadata.removeTag', {
	path: 'C:\\Music\\song.flac',
	tags: ['COMMENT', 'LYRICS'],
});
```

### metadata.write

<!-- api-schema:begin metadata.write -->
Queue a tag write to one track and return at once. foobar2000 writes the file in the background and reports the outcome as `metadata:writeComplete`, broadcast to every window. A request that leaves nothing to write succeeds without dispatching. A WAV file that would hold non-ASCII tag text after the write is refused with `NOT_SUPPORTED` (`details.reason` is `wavInfoNonAscii`) and left untouched, because foobar2000 stores WAV tag text as ASCII in the RIFF INFO chunk and turns every other character into `?`. A conflicting file lock fails with `WRITE_LOCKED` and a `holder`. Pass `dryRun: true` to run a zero-hydration cloud preflight without writing; when `dryRun` is `false` and `allowHydration` is `false` (the host default), an online-only cloud placeholder is refused with `CLOUD_HYDRATION_REQUIRED` and structured `details`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `path` | `string` | Yes | Track path; a `\|subsong:N` suffix or a trailing `#N` selects a subsong. Must not be empty. |
| `tags` | `Record<string, any>` | Yes | Tags to change, keyed by name. Names are upper-cased, so keys that differ only in case name the same tag. `null`, an empty string or an empty array removes the tag. A non-empty string array replaces all values of the tag, preserving order, duplicates and whitespace without splitting commas or semicolons. Every array element must be a non-empty string without NUL; an invalid element fails this track with `INVALID_PARAMS` before any of its tags are queued, with the tag name and zero-based element index in the error. A scalar string is written as it is; an integer or a fraction is written as its decimal text (`2.5` becomes `2.500000`). Boolean and object values are ignored. File formats and tag writers may limit multivalue support; the completion event reports the final write result. |
| `cueIndex` | `integer` | No | Subsong index that wins over a suffix in `path`; negative values are ignored. Default: `-1`. |
| `dryRun` | `boolean` | No | When `true`, inspect target cloud attributes without reading file contents, acquiring locks or queuing any write, and return the preflight summary under `preflight`. Default: `false`. |
| `allowHydration` | `boolean` | No | Whether to allow writing online-only / offline cloud placeholder files that would trigger hydration. Omitted defaults to `false` on the host (MCP applies profile-based defaults: `false` in `user`, `true` in `dev`). |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `path` | `string` | The path as given. |
| `note` | `string` | `No tags to update` when nothing was left to write, a dry-run note when `dryRun` is `true`, or a reminder that the outcome arrives as `metadata:writeComplete`. |
| `dispatched` | `boolean` | `true` when the write was dispatched; `false` on `dryRun`; absent when there was nothing to write. |
| `dryRun` | `boolean` | `true` when the call ran in `dryRun` mode without queuing a write. |
| `preflight` | `MetadataWritePreflight` | Zero-hydration cloud preflight summary; present when `dryRun` is `true`. |
| `preflight.trackCount` | `integer` | Total number of requested track entries inspected. |
| `preflight.fileCount` | `integer` | Number of distinct physical files resolved from the requested tracks (CUE / multi-subsong tracks sharing one file are counted once). |
| `preflight.estimatedBytes` | `integer` | Estimated total bytes across distinct physical files that would be hydrated (zero content read). |
| `preflight.unknown` | `integer` | Number of distinct entries whose cloud state could not be determined from local file attributes (e.g. non-local URI, network share, or missing file). |
| `preflight.toHydrateTotal` | `integer` | Total number of distinct physical files that would trigger hydration (before truncation). |
| `preflight.truncated` | `boolean` | `true` when `toHydrate` was truncated to the response cap (`toHydrate.length < toHydrateTotal`). |
| `preflight.toHydrate` | `MetadataWritePreflightItem[]` | Distinct physical files that would trigger hydration, capped to avoid oversized responses. |
| `preflight.toHydrate[].path` | `string` | First requested track path that resolves to this physical file. |
| `preflight.toHydrate[].filePath` | `string` | Resolved local native filesystem path of the physical file. |
| `preflight.toHydrate[].trackCount` | `integer` | Number of requested tracks in this call that share this physical file. |
| `preflight.toHydrate[].estimatedBytes` | `integer` | Estimated logical file size in bytes from filesystem metadata (zero content read); omitted when unavailable. |
| `preflight.toHydrate[].attrs` | `integer` | Raw Win32 file attribute bits that flagged this file as requiring hydration. |
| `handlePath` | `string` | Path of the handle the write targets, as foobar2000 stores it; present when dispatched. |
| `subsong` | `integer` | Subsong the write targets; present when dispatched. |
| `tagsApplied` | `Record<string, any>` | Every tag queued, keyed by its upper-case name: the string, number or non-empty string array given for a write, `null` for a removal (including an empty array). Present when dispatched. |
| `tagsSet` | `integer` | Number of tag fields set, not the number of values; present when dispatched. |
| `tagsRemoved` | `integer` | Number of tag fields removed, including those given as empty arrays; present when dispatched. |
| `requestId` | `integer` | Process-wide request ID, increasing from 1. Returned even when there is nothing to write. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

::: tip Write Lifecycle
`metadata.write` returns `dispatched: true` immediately, indicating that the task has been accepted into foobar2000's background write queue. Actual completion is announced broadcast-wide via the `metadata:writeComplete` event.
:::

```js
await fb2k.invoke('metadata.write', {
	path: 'C:\\Music\\song.flac',
	tags: { TITLE: 'New Title', ARTIST: 'New Artist' },
});
```

### metadata.writeBatch

<!-- api-schema:begin metadata.writeBatch -->
Queue one `metadata.write` per entry and report how many went through. A dispatched write reports its own outcome later as `metadata:writeComplete`, so a file that does not exist still counts here. The batch reserves all files it will write before it queues any item. A lock conflict fails the whole batch with `WRITE_LOCKED` and a `busy` list. Pass `dryRun: true` to run a zero-hydration cloud preflight without locking or queuing writes; when `dryRun` is `false` and `allowHydration` is `false` (the host default), any online-only cloud placeholder detected during preflight or the pre-dispatch re-check fails the whole batch with `CLOUD_HYDRATION_REQUIRED` and structured `details` before any item is queued. Other entry-level failures still return `OPERATION_FAILED` with `successCount`, `failCount` and `errors` while letting the valid entries queue. The response and all completion events for this batch share one `requestId`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `items` | `MetadataWriteBatchItem[]` | Yes | Writes to queue, one per entry, in this order. An entry that is not an object, holds a member other than `path`, `tags` and `cueIndex`, or has no string `path` fails the call with `INVALID_PARAMS`. Every path is checked before anything starts; one refused path, an empty string included, fails the whole call with `PERMISSION_DENIED`. An empty list is an empty success. |
| `items[].path` | `string` | Yes | Track path, as in `metadata.write`. Must not be empty. |
| `items[].tags` | `any` | No | Tags to change, as in `metadata.write`. An entry whose `tags` is missing or not an object is reported in `errors` as `Missing tags` instead of refusing the call. An invalid array value also fails only this entry before any of its tags are queued; other entries still run. |
| `items[].cueIndex` | `integer` | No | Subsong index for this entry, as in `metadata.write`. Default: `-1`. |
| `dryRun` | `boolean` | No | When `true`, inspect target cloud attributes without reading file contents, acquiring locks or queuing any write, and return the preflight summary under `preflight`. Default: `false`. |
| `allowHydration` | `boolean` | No | Whether to allow writing online-only / offline cloud placeholder files that would trigger hydration. Omitted defaults to `false` on the host (MCP applies profile-based defaults: `false` in `user`, `true` in `dev`). |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `successCount` | `integer` | Entries whose write was dispatched or had nothing to write; each dispatched write reports its outcome as `metadata:writeComplete`. |
| `failCount` | `integer` | Entries that failed; always `0` on success, since a failed entry fails the call. |
| `errors` | `MetadataWriteBatchError[]` | The failed entries; always empty on success, since a failed entry fails the call. |
| `errors[].path` | `string` | The entry's path. |
| `errors[].error` | `string` | Why it failed: `Missing tags`, or the error `metadata.write` gives for that path. |
| `requestId` | `integer` | Process-wide request ID, shared by all completion events for this batch. |
| `dryRun` | `boolean` | `true` when the call ran in `dryRun` mode without queuing any write. |
| `preflight` | `MetadataWritePreflight` | Zero-hydration cloud preflight summary; present when `dryRun` is `true`. |
| `preflight.trackCount` | `integer` | Total number of requested track entries inspected. |
| `preflight.fileCount` | `integer` | Number of distinct physical files resolved from the requested tracks (CUE / multi-subsong tracks sharing one file are counted once). |
| `preflight.estimatedBytes` | `integer` | Estimated total bytes across distinct physical files that would be hydrated (zero content read). |
| `preflight.unknown` | `integer` | Number of distinct entries whose cloud state could not be determined from local file attributes (e.g. non-local URI, network share, or missing file). |
| `preflight.toHydrateTotal` | `integer` | Total number of distinct physical files that would trigger hydration (before truncation). |
| `preflight.truncated` | `boolean` | `true` when `toHydrate` was truncated to the response cap (`toHydrate.length < toHydrateTotal`). |
| `preflight.toHydrate` | `MetadataWritePreflightItem[]` | Distinct physical files that would trigger hydration, capped to avoid oversized responses. |
| `preflight.toHydrate[].path` | `string` | First requested track path that resolves to this physical file. |
| `preflight.toHydrate[].filePath` | `string` | Resolved local native filesystem path of the physical file. |
| `preflight.toHydrate[].trackCount` | `integer` | Number of requested tracks in this call that share this physical file. |
| `preflight.toHydrate[].estimatedBytes` | `integer` | Estimated logical file size in bytes from filesystem metadata (zero content read); omitted when unavailable. |
| `preflight.toHydrate[].attrs` | `integer` | Raw Win32 file attribute bits that flagged this file as requiring hydration. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

```js
const res = await fb2k.invoke('metadata.writeBatch', {
	items: [
		{ path: 'C:\\Music\\song.flac', tags: { GENRE: 'Ambient' } },
		{ path: 'C:\\Music\\other.flac', tags: { GENRE: 'Ambient' } },
	],
});
if (res.success === false) throw new Error(res.error);
const { successCount, failCount } = res;
```

### metadata.writeLocks

<!-- api-schema:begin metadata.writeLocks -->
List currently held tag-write locks shared by this component's windows.

This method takes no parameters.

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `locks` | `MetadataWriteLock[]` | Active file locks. |
| `locks[].key` | `string` | Opaque file key, based on filesystem identity or a canonical path. |
| `locks[].path` | `string` | Path as given by the first entry that reserved this file. |
| `locks[].handlePath` | `string` | foobar2000 handle path of that entry. |
| `locks[].subsong` | `integer` | Target subsong of that entry. The lock covers the file. |
| `locks[].requestId` | `integer` | Request that holds the lock. |
| `locks[].since` | `number` | Acquisition time in Unix milliseconds. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

The component shares these locks across its WebViews. A lock covers the whole file, so different subsongs of the same file contend. The volume serial and file ID identify the file when available. If Windows cannot provide an identity, the lock falls back to the canonical path. Two aliases with different canonical paths can then be treated as different files.

The lock is acquired before dispatch and released on the host's completion callback or when dispatch fails. A batch reserves all its writable targets together. Every conflicting item appears in `busy` as `{ path, subsong, holder }`, and none of the batch's entries are dispatched if any target is busy. Entries in one batch targeting the same file share a lock until their callbacks have all arrived. A single-write conflict reports `holder` directly. Both forms of `holder` contain `requestId`, `path`, `since`, and `subsong`.

A 120-second timeout frees a stale lock. The timeout leaves the host write running and its status can remain `pending`. The locks cover `metadata.write`, `metadata.writeBatch`, `metadata.removeTag`, `metadata.removeField`, and other callers that use the same tag-write implementation. Native foobar2000 property pages and shortcuts that invoke the native editor bypass these locks. The component can enforce mutual exclusion only among those tag-write entry points.

### metadata.writeStatus

<!-- api-schema:begin metadata.writeStatus -->
Poll a dispatched tag write by its process-wide request ID. Missing, expired and evicted entries return `unknown` with `success: true`.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `requestId` | `integer` | Yes | Process-wide request ID from a tag-write receipt. |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `requestId` | `integer` | The requested ID. |
| `phase` | `"pending" \| "applied" \| "rejected" \| "cancelled" \| "unknown"` | State of the dispatched write or batch. |
| `code` | `integer` | Host completion code. Present in a terminal phase. |
| `status` | `string` | Host status, as in `metadata:writeComplete`. Present in a terminal phase. |
| `path` | `string` | Path as given. Present for known single writes. |
| `handlePath` | `string` | foobar2000 handle path. Present for known single writes. |
| `subsong` | `integer` | Target subsong. Present for known single writes. |
| `dispatchedAt` | `number` | First dispatch time in Unix milliseconds. |
| `completedAt` | `number` | Completion time in Unix milliseconds. Present in a terminal phase. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

Poll with the `requestId` from the dispatch receipt. The query succeeds with `pending` while waiting for the host. Completion code `0` gives `applied` with status `success`, code `1` gives `cancelled` with status `aborted`, and every other code gives `rejected` with status `error`. The host reports the same code and status in `metadata:writeComplete`.

A batch remains `pending` until all dispatched entries report back. Any rejection makes the batch `rejected`, otherwise any cancellation makes it `cancelled`, and all successful callbacks give `applied`. The returned code comes from the first callback in the final phase. Refer to the receipt for per-item dispatch errors and the event for individual file outcomes.

The process retains up to 512 requests for 15 minutes from dispatch, evicting the oldest when full. A request with no dispatched writes or a record that has expired or been evicted returns `unknown`. Restarting foobar2000 clears the history and restarts request numbering.

## Events

### metadata:writeComplete

Broadcast to all open windows when asynchronous writing started by `metadata.write`, `metadata.writeBatch`, `metadata.removeTag` or `metadata.removeField` completes.

| Field | Type | Description |
| --- | --- | --- |
| `operation` | `string` | Initiating operation (`"write"` or `"removeTag"`) |
| `path` | `string` | Audio file path |
| `subsong` | `number` | Target subsong index |
| `code` | `number` | Completion status code (`0` success, `1` aborted, `2` error) |
| `success` | `boolean` | Whether the write succeeded |
| `status` | `string` | Status identifier (`"success"`, `"aborted"`, or `"error"`) |

```js
fb2k.on('metadata:writeComplete', (e) => {
    if (e.success) {
        console.log(`Write complete: ${e.path} subsong=${e.subsong}`);
    } else {
        console.error(`Write failed: ${e.status}`);
    }
});
```

## Usage notes

- `metadata.read`, `metadata.readByPath`, and `metadata.readRaw` all accept `path` and an optional `cueIndex` (default `-1`); a `path|subsong:N` value or `cueIndex` selects a container subsong. `metadata.readRaw` bypasses the metadb cache, and its successful result adds `source: "file"` to the structured `{ success, path, tags, info }` shape of `metadata.read`.
- `metadata.write`, `metadata.removeTag`, and the compatibility endpoint `metadata.removeField` dispatch asynchronous updates. Check the outcome with `metadata.writeStatus` or listen for the broadcast `metadata:writeComplete`.
- `metadata.embedArtwork` requires a non-empty `path` and **raw Base64 image bytes** in `imageData`. Do not pass a `data:image/...;base64,` header, a `base64:` marker, or an `fb2k://` URL; strip a standard Data URL at its first comma before invoking this endpoint. `type` defaults to `front`; `cover_front` and `cover_back` are accepted as aliases for `front` and `back`, and any other value fails with `INVALID_PARAMS`. `target` is an array: omitted it defaults to `embedded`, and accepts `embedded`, `file`, and `all` (both) in any combination, while a plain string such as `"file"` fails with `INVALID_PARAMS` (the SDK helpers wrap a single target string in a one-element array). With both targets, each outcome is reported under `results`; the call succeeds when either target succeeds, and fails with `OPERATION_FAILED` (still carrying `results`) only when both fail.
- `metadata.removeEmbeddedArt` removes one picture `type`, or all pictures when `type` is omitted or `removeAll` is `true`. It requires a format that supports the `album_art_editor` interface.
