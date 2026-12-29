# 光源上限突破（Light Limit Fix）配置指南

[English](README.md) | **简体中文**

在 `CommonwealthShaders.toml` 中启用 `[features.LightLimitFix] load = true` 以及 `[shader_ownership]` 下的 `bsdf_light`、`df_tiled_lighting`、`effect` 和 `bswater` 目标后重启游戏即可生效。

## 光源衰减规则文件（`Lights\*.toml`）

将自定义光源规则文件放置于 `Data\F4SE\Plugins\CommonwealthShaders\Lights\*.toml`。该 FO4 专用 TOML 格式替代了 Skyrim 版本的 LIGH 扩展位与复用聚光字段（架构差异见 [LightLimitFix 差异文档](../../docs/deviations/LightLimitFix.md)）。原生记录标志与衰减系数不会被修改；显式关闭的条目将保持原版衰减与颜色。

### 未配置光源自动推导（`derive_unauthored_lights`）

- `[features.LightLimitFix.settings] derive_unauthored_lights`（默认 `false`，下次启动生效）设为 `true` 时，会在光源创建时将所有未写入 TOML 的光源由原版衰减曲线自动转换为平方反比物理衰减；设为 `false` 则仅对 TOML 显式配置的光源启用平方反比衰减。
- 凡匹配到 TOML 条目（基础表单 `[[lights]]` 或放置引用 `[[references]]`）的光源均以 TOML 为准：省略字段取默认值（强度倍率 `1.0`），不会与自动推导结果混用。
- 自动推导仅填充 `inverse_square`、`size`（使半强度距离匹配原版曲线，钳制在 `[0.01, 50)` 内）与强度倍率（匹配原版曲线在半径内的 $d^2$ 加权总能量），并保持原版半径。径向标量为 `0`、原版能量非正或半径 $\le 0.1$ 的光源维持原版行为。

### TOML 语法示例

```toml
[[lights]]
plugin = "MyLights.esp"
form_id = 0x800
inverse_square = true
linear = true
cutoff = 1.0
size = 1.41421356

[[references]]
plugin = "MyLights.esp"
form_id = 0x801
inverse_square = false
```

- `[[lights]]` 对应 `LIGH` 基础表单；`[[references]]` 对应世界中的放置引用（`REFR`）。
- `form_id` 必须为插件内的非零本地 FormID（不含排序前缀）。
- 多个 TOML 文件按文件名顺序合并，后加载的字段覆盖先前字段；引用条目覆盖基础表单并继承未填写的字段。
- 类型非法、未知字段或非有限数值会导致整份文件被拒绝加载；缺失或类型不匹配的 FormID 会记录日志并忽略。修改 TOML 后需重启游戏生效。

| 字段 | 默认值 | 说明 |
|---|---|---|
| `inverse_square` | `false` | 是否对该光源启用平方反比物理衰减 |
| `linear` | `false` | 单光源线性色彩标志 |
| `cutoff` | `1.0` | 钳制于 `0.01–1.0`；恰好为 `1.0` 时非阴影光源自动取 `0.05`、阴影光源取 `0.022` |
| `size` | $\sqrt{2}$ | 光源等效尺寸（米）；`>= 50` 时回退为 $\sqrt{2}$，否则钳制于 `0.01–50` |

## 局部阴影（特效与水体受光）

`[features.LightLimitFix.settings] enable_local_shadows`（默认 `false`，实时生效）允许投射阴影的本地光源将自身阴影应用于烟雾、火焰、降雨与水体等前向物体：

- 每盏阴影光源的阴影贴图在引擎渲染完成后自动复制至缓存切片，于首次复制后的下一帧开始投射阴影；
- `local_shadow_slots`（`4–64`，默认 `16`）限制同时缓存的阴影光源数；超出上限的阴影光源将被跳过；
- `local_shadow_resolution` 可选 `"512"`、`"1024"`（默认）或 `"2048"`；
- `local_shadow_samples` 可选 `"1"`、`"4"` 或 `"8"`；`local_shadow_filter_scale` 范围 `0.25–2.0`。

光源最终强度为原版动态调光值 $\times 4 \times$ 推导倍率；聚光灯锥角、光斑贴图、阴影测试、半球/盒体遮罩及游戏原生排除规则均独立保留。
