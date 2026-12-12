# 本地字体

四支 woff2 都是子集，由 `tools/subset-fonts.py` 从完整字体里切出来，覆盖官网当前
所有文案（含 `version.txt` 里的更新日志）。Noto Sans SC 和 Manrope 是变量字体，
一支文件覆盖全部字重。

| 文件 | 字体 | 字重 | 体积 |
| --- | --- | --- | --- |
| `noto-sans-sc.woff2` | Noto Sans SC | 100–900（变量） | 约 207 KB |
| `manrope.woff2` | Manrope | 200–800（变量） | 约 22 KB |
| `dm-mono-400.woff2` | DM Mono | 400 | 约 14 KB |
| `dm-mono-500.woff2` | DM Mono | 500 | 约 14 KB |

早先是 Google Fonts 那套按 `unicode-range` 切片的做法：中文字体被切成一百多个分片，
一屏中文要并发拉几十个文件。站点托管在境外，每个请求都要一次跨境往返，字体比页面
本身慢得多，所以改成整支子集。

三种字体都是 SIL Open Font License 1.1，允许自托管与随站点分发。

## 改了文案之后

```bash
python tools/subset-fonts.py
```

脚本会比对 `index.html`、`group.html`、`script.js`、`motion.js` 和 `version.txt` 里出现的
所有字符重新切片，源字体自动下到 `tools/work/`（不入库）。子集里没有的字会落到字体栈
后面的 `system-ui` / 系统中文，不会出现方块，但字形会和正文不一致——所以新文案进
仓库时顺手跑一次。

`tools/work/` 已加进 `.gitignore`。
