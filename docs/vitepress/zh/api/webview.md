# WebView API

`webview` 命名空间的方法。它的事件（如 `webview:processFailed`）见[事件 API](./events.md)。

## webview

### webview.getSource

<!-- api-schema:begin webview.getSource -->
获取调用方 WebView 页面的加载来源。来源包括开发服务器、自定义 URL、模板文件夹或内置「Frontend not found」缺省页。宿主在发起导航时记录来源；页面后续自行重定向仍返回该记录。调用方非本插件 WebView 或尚未加载页面时返回 `NOT_FOUND`

无参数。

**返回值**

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `source` | `"devServer" \| "url" \| "panelTemplate" \| "activeTemplate" \| "componentDirectory" \| "defaultTemplate" \| "builtInPage"` | 页面加载来源。`devServer`：开发服务器；`url`：面板配置 URL 或传给 `window.createPopup` 的绝对 URL；`panelTemplate`：面板独立模板；`activeTemplate`：全局活动模板；`componentDirectory`：组件内置资源目录（`foo_ui_webview2_resources\dist`）；`defaultTemplate`：回退默认模板（`webview-ui\default`，各前序目录均缺失 `index.html` 时使用）；`builtInPage`：各模板均未找到 `index.html` 时展示的内置缺省页 |
| `directory` | `string` | 映射到虚拟域 `https://foo-ui-webview2.local/` 的本地目录绝对路径（仅在四种目录类来源下存在） |
| `templateName` | `string` | 已加载的模板文件夹名称（仅在 `panelTemplate`、`activeTemplate` 与 `defaultTemplate` 来源下存在） |
| `url` | `string` | 宿主导航的目标地址（仅在 `devServer` 与 `url` 来源下存在） |
| `activeTemplateName` | `string` | 当前配置的全局活动模板名称（可能与实际加载的模板不一致） |
| `templatesDirectory` | `string` | 存放模板的根目录绝对路径（对应配置目录下的 `webview-ui`） |

成功时 `success` 为 `true`；失败时返回 `{ success: false, error, code }`，`code` 见[错误码](../reference/errors.md)。
<!-- api-schema:end -->

返回结果描述宿主加载当前页面时的上下文。`activeTemplateName` 在调用时动态读取：对于来自活动模板的页面，比对该字段与 `templateName` 即可获知用户是否在页面加载后切换了全局活动模板。

```js
const source = await fb2k.invoke('webview.getSource');
if (source.success === false) throw new Error(source.error);
if (source.directory) {
	console.log(`从 ${source.directory} 加载了 ${source.templateName ?? '页面'}`);
}
```

### webview.getAutomationStatus

<!-- api-schema:begin webview.getAutomationStatus -->
读取自动化桥接（CDP 远程调试）开关状态，不暴露端口、DevTools 开关或重启控制。仅允许独立主窗口或宿主受管 DUI/CUI 面板中来自本地模板目录的页面调用；弹出窗口、菜单覆盖层以及来自 `url`、`devServer`、`builtInPage` 的页面均以 `PERMISSION_DENIED` 拒绝

无参数。

**返回值**

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `supported` | `boolean` | 当前组件支持自动化桥接开关 API，固定返回 `true` |
| `configEnabled` | `boolean` | 持久化配置值（与偏好设置 Developer 子页同一真源，改动后需重启 foobar2000 生效） |
| `activeThisProcess` | `boolean` | 本进程快照：当前进程创建 WebView2 环境时是否实际开启了 CDP 调试端口 |

成功时 `success` 为 `true`；失败时返回 `{ success: false, error, code }`，`code` 见[错误码](../reference/errors.md)。
<!-- api-schema:end -->

> **调用限制**：仅独立主窗口（含后台模式主窗口）或宿主受管 DUI/CUI 面板、且页面加载来源为本地模板目录（`GetFrontendOrigin().kind == Directory`）时可调用。`PopupWindow`、`MenuOverlayHost` 以及来源为 `url`、`devServer`、`builtInPage` 的页面均以 `PERMISSION_DENIED` 拒绝。此接口不暴露调试端口、DevTools 开关或任何重启控制。

```js
const status = await fb2k.invoke('webview.getAutomationStatus');
if (status.success === false) {
	// 老版本组件返回 METHOD_NOT_FOUND；非主窗口或非本地模板返回 PERMISSION_DENIED
	throw new Error(status.error);
}
console.log(status.configEnabled, status.activeThisProcess);
```

### webview.setAutomationEnabled

<!-- api-schema:begin webview.setAutomationEnabled -->
开关自动化桥接（CDP 远程调试）配置（与偏好设置 Developer 子页共享同一真源，改动需重启 foobar2000 后生效）。仅允许独立主窗口或宿主受管 DUI/CUI 面板中来自本地模板目录的页面调用，其余调用方或来源以 `PERMISSION_DENIED` 拒绝。由 `false` 切为 `true` 时会弹出原生 Windows 二次确认框，取消则不写入配置并返回 `USER_CANCELED`；由 `true` 切为 `false` 免确认直通

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `enabled` | `boolean` | 是 | 目标开关状态（`true` 为启用，`false` 为关闭） |

**返回值**

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `supported` | `boolean` | 当前组件支持自动化桥接开关 API，固定返回 `true` |
| `changed` | `boolean` | 本次调用是否实际变更了持久化配置值 |
| `configEnabled` | `boolean` | 本次调用后的持久化配置值 |
| `activeThisProcess` | `boolean` | 本进程快照：当前进程是否实际开启了 CDP 调试端口 |

成功时 `success` 为 `true`；失败时返回 `{ success: false, error, code }`，`code` 见[错误码](../reference/errors.md)。
<!-- api-schema:end -->

> **调用限制与二次确认**：
> - 仅独立主窗口（含后台模式主窗口）或宿主受管 DUI/CUI 面板、且来源为本地模板目录时可调用；其余调用方（如 `PopupWindow`、`MenuOverlayHost`）或来源（`url`、`devServer`、`builtInPage`）一律返回 `PERMISSION_DENIED`。
> - 仅写与偏好设置 Developer 子页同一真源的 CDP 远程调试开关（不新增配置 GUID，且 CDP 端口固定绑定 `127.0.0.1`），改动需重启 foobar2000 生效。
> - 由 `false` 切为 `true` 时，组件会弹出一次原生 Windows 确认框；用户取消则不写入配置并返回 `USER_CANCELED`。由 `true` 切为 `false` 免确认直通。
> - 每次成功变更都会在 foobar2000 控制台输出安全审计日志，并在 `fb2k::configStore` 独立键中记录最近一次变更的时间戳、来源与模板名。

```js
const res = await fb2k.invoke('webview.setAutomationEnabled', { enabled: true });
if (res.success === false) {
	if (res.code === 'USER_CANCELED') {
		console.log('用户取消了启用确认');
	} else if (res.code === 'PERMISSION_DENIED') {
		console.log('仅主窗口/宿主受管面板的本地模板可调用');
	}
}
```
