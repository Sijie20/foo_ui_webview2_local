# WebView API

The `webview` namespace provides diagnostic inspection of the calling WebView2 instance. Lifecycle events, such as `webview:processFailed`, are listed in [Events API](./events.md).

## webview

### webview.getSource

<!-- api-schema:begin webview.getSource -->
Report where the host loaded the calling WebView's page from: the development server, a URL, a template folder, or the built-in "Frontend not found" page. The host records this when it submits the navigation; a page that later navigates elsewhere by itself is still reported by that record. Fails with `NOT_FOUND` when the caller is not a WebView of this plugin or the host has not loaded a page into it.

This method takes no parameters.

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `source` | `"devServer" \| "url" \| "panelTemplate" \| "activeTemplate" \| "componentDirectory" \| "defaultTemplate" \| "builtInPage"` | Where the page came from. `devServer`: the development server. `url`: a URL from the panel's configuration, or an absolute URL passed to `window.createPopup`. `panelTemplate`: the panel's own template. `activeTemplate`: the global active template. `componentDirectory`: `foo_ui_webview2_resources\dist` in the component's folder. `defaultTemplate`: `webview-ui\default`, reached because the folders before it had no `index.html`. `builtInPage`: the page shown when no folder had an `index.html`. |
| `directory` | `string` | Folder mapped to `https://foo-ui-webview2.local/`; present for the four folder sources. |
| `templateName` | `string` | Name of the template folder that was loaded; present for `panelTemplate`, `activeTemplate` and `defaultTemplate`. |
| `url` | `string` | Address the host navigated to; present for `devServer` and `url`. |
| `activeTemplateName` | `string` | The global active template as configured now, which can differ from the one loaded. |
| `templatesDirectory` | `string` | Folder that holds the templates, `webview-ui` under the foobar2000 profile. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

The result describes the page as originally loaded by the host. `activeTemplateName` is read at the time of the call: for a page loaded from the active template, comparing it with `templateName` shows whether the user has picked another template since.

```js
const source = await fb2k.invoke('webview.getSource');
if (source.success === false) throw new Error(source.error);
if (source.directory) {
	console.log(`Loaded ${source.templateName ?? 'a page'} from ${source.directory}`);
}
```

### webview.getAutomationStatus

<!-- api-schema:begin webview.getAutomationStatus -->
Read the automation bridge (CDP remote debugging) toggle state without exposing ports, DevTools settings, or restart controls. Only callable from the standalone main window or a host-managed DUI/CUI panel whose page was loaded from a local template directory; popup windows, menu overlays, and pages loaded from `url`, `devServer`, or `builtInPage` fail with `PERMISSION_DENIED`.

This method takes no parameters.

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `supported` | `boolean` | Always `true` when returned by a component build that implements this API. |
| `configEnabled` | `boolean` | Persisted configuration value shared with the Developer preferences page (takes effect after restarting foobar2000). |
| `activeThisProcess` | `boolean` | Process-level snapshot of whether the CDP debugging port was actually opened when this process created its WebView2 environment. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

> **Access restriction**: Only callable from the standalone main window (including the background-mode main window) or a host-managed DUI/CUI panel whose page was loaded from a local template directory (`GetFrontendOrigin().kind == Directory`). Calls from `PopupWindow`, `MenuOverlayHost`, or pages loaded from `url`, `devServer`, or `builtInPage` fail with `PERMISSION_DENIED`. Port configuration, DevTools settings, and restart controls are never exposed.

```js
const status = await fb2k.invoke('webview.getAutomationStatus');
if (status.success === false) throw new Error(status.error);
console.log(status.configEnabled, status.activeThisProcess);
```

### webview.setAutomationEnabled

<!-- api-schema:begin webview.setAutomationEnabled -->
Enable or disable the automation bridge (CDP remote debugging) configuration shared with the Developer preferences page; changes take effect after restarting foobar2000. Only callable from the standalone main window or a host-managed DUI/CUI panel whose page was loaded from a local template directory; other callers or origins fail with `PERMISSION_DENIED`. Switching from `false` to `true` shows a native Windows confirmation dialog first; canceling leaves the setting untouched and fails with `USER_CANCELED`. Switching from `true` to `false` applies without confirmation.

| Parameter | Type | Required | Description |
| --- | --- | --- | --- |
| `enabled` | `boolean` | Yes | Desired automation bridge configuration state (`true` to enable, `false` to disable). |

**Returns**

| Field | Type | Description |
| --- | --- | --- |
| `supported` | `boolean` | Always `true` when returned by a component build that implements this API. |
| `changed` | `boolean` | Whether the persisted configuration value actually changed during this call. |
| `configEnabled` | `boolean` | Persisted configuration value after the call. |
| `activeThisProcess` | `boolean` | Process-level snapshot of whether the CDP debugging port was actually opened in this process. |

`success` is `true` on success. On failure the response is `{ success: false, error, code }`; see [Error codes](../reference/errors.md) for `code`.
<!-- api-schema:end -->

> **Access restriction & native confirmation**:
> - Only callable from the standalone main window (including the background-mode main window) or a host-managed DUI/CUI panel whose page was loaded from a local template directory; other callers (`PopupWindow`, `MenuOverlayHost`) or origins (`url`, `devServer`, `builtInPage`) fail with `PERMISSION_DENIED`.
> - Shares the same single-source-of-truth setting as the Developer preferences page (no new configuration GUID; CDP binds to `127.0.0.1` only). Changes take effect after restarting foobar2000.
> - Transitioning from `false` to `true` shows a native Windows confirmation dialog; canceling leaves the configuration untouched and fails with `USER_CANCELED`. Transitioning from `true` to `false` applies without confirmation.
> - Every persisted change emits a security audit line to the foobar2000 console and records the latest change (timestamp, source, template name) under an independent `fb2k::configStore` key.

```js
const res = await fb2k.invoke('webview.setAutomationEnabled', { enabled: true });
if (res.success === false) {
	if (res.code === 'USER_CANCELED') {
		console.log('User canceled the native confirmation dialog');
	} else if (res.code === 'PERMISSION_DENIED') {
		console.log('Only local templates in the main window or a host-managed panel can change this setting');
	}
}
```
