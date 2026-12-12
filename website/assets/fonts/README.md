# 本地字体

`fonts.css` 是从 Google Fonts 的 `css2` 接口取下的规则，只把 `src` 换成了同目录下的文件，
`unicode-range` 和切片方式原样保留，浏览器仍然只下载实际用到的那几片。

| 目录 | 字体 | 用途 |
| --- | --- | --- |
| `manrope/` | Manrope 400–800 | 界面正文与标题 |
| `dmmono/` | DM Mono 400/500 | 版本号、群号等数字 |
| `notosanssc/` | Noto Sans SC 400–800 | 中文回退 |

三种字体都是 SIL Open Font License 1.1，允许自托管与随站点分发。

换字体或加字重时，重新取一次 Google Fonts 的 CSS，替换 `src` 里的前缀即可，文件名可以不变。
