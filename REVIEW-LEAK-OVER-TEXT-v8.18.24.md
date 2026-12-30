# 请本地 Agent 检查：漏光斑压歌词实现 v8.18.21–v8.18.24（Woody）

背景：用户指出原视频斑点会与歌词重叠、当前实现斑点避开歌词；Gemini 给了
`TODO-LEAK-OVER-TEXT.md`，Woody 核对后亲自实现并迭代四版。以下请逐项检查，
尤其性能与真机项（Woody 只有 host 预览，无真机数据）。

## 提交链
- `95ca78e` v8.18.21：`blit_text` 合并单遍 + `blend_leak` 雾化透叠
  （out = text*keep + leak，lf 由底层漏光 R 通道驱动，系数后调至 220）；
  `edge_w` 中心下限 77→148；`layer_burn` bwid 36%、中偏 epoch 位置、
  sin^2 归零包络、宽缓三次衰减；`BURN_W` 宏 24%→40%；
  齿孔辉光 capv 166→255。Stage A/结尾黑胶 `blend_leak=0` 保持原双遍，
  Stage B 歌词行+副标题 `blend_leak=1`。
- `4eeb2ee` tune：真实 deck 预览后 og 160→255、fold 门控 sum>=96→64、
  雾化系数 150→180、burn alpha 0.38→0.22、衰减 1.10→0.85。
- `47ecf6d` v8.18.22：Mixkit 48011 漏光帧重烘（black cut 0.06、
  gamma 1.3、覆盖率钳位 0.20，原 0.14/1.75/0.12）；fold 门控 64→24。
  ⚠️ 门控 24 有让 v8.18.9 暗横纹复发的风险，真机重点看。
- `74caa3e` v8.18.23：burn epoch 位置改到歌词区中偏
  （x 8/18/30/42%，y 22/30/38/48%），半径正弦噪声扭曲（不规则边缘），
  alpha 0.16、bwid 30%；漏光 alpha 净 x1.1、雾化系数 220；
  `clamp255` 无分支写法 v>510 溢出变绿，改普通 clamp。
- `e399d62`+`15aad25` v8.18.24：Scorch sweep 真实素材烘进
  `film_overlay_data.h`（`tools/make_film_overlay.py` layers 加 sweep，
  头文件 2.9MB→6.2MB，索引像素 2.28MB，请确认 app 分区余量）；
  `layer_sweep` 每 15s 以 2.25s sin 包络 additive 压过歌词，
  软阈值 k = gain*(sum-180)/120，gain 峰值 255。

## Woody 已验证（host）
- strip-split parity：假 deck 14 组整帧 vs 41 行 strip 逐字节一致
  （v8.18.21 时；之后改动未重跑 parity，请补跑 27 组）。
- 真实 deck（用户 LRC + char-onsets，61 卡，未提交）整首 764 帧预览；
  40–85s 12fps 视频已给用户。注意本地烘焙 61 卡 vs 你处 62 卡
  （keep 列表差异），以你处 deck 为准。

## 请检查
1. 性能：`layer_sweep` 全窗逐像素（322x322，含 palette 查表与 add_px）
   在 sweep 活跃的 2.25s 内每帧成本；`blit_text` 单遍后 text_us；
   帧率是否仍 ≥19.4fps（20 cap）、有无复位、int 堆变化
   （BURN_W 扩大 + sweep 数据在 flash 不占 RAM，但确认）。
2. 真机观感：斑是否明确压过笔画且不糊字；fold 门控 24 暗横纹是否复发；
   sweep 云团是否铺满黑底破坏浮空；burn 椭圆感是否仍明显；
   齿孔辉光 capv=255 后边缘文字是否过曝。
3. 正确性：`blit_text` 六个调用点 blend_leak 取值
   （Stage A 两处 0、结尾两处 0、歌词两处 1）；
   emu 噪点在 core_scale<230 关闭与原行为一致；
   `layer_sweep` 在 strip range 下 y0/y1 边界与 parity；
   sweep 周期与卡界无关（固定 15s），是否应改卡界触发请评估。
4. 参数可调点：sweep 周期 15s / gain 255 / 阈值 180/120；
   burn alpha 0.16；雾化系数 220；og 255。用户尚未上机确认强度，
   以真机观感为准调整并记录。

## 未做/已知局限
- 常驻漏光仍偏淡，主力斑是 burn + sweep；素材光形态不规则但强度有限。
- 两段式 PSRAM 刷屏未做（你已验证 DMA 不可行），撕裂靠 4Hz 静帧+随机相位。
- Gemini TODO 中 v 钳位/burst 倍率 v8.18.20 已落地，未重复改；
  corner_burn 保持 125（Gemini 建议 150–180 实为调高）。
