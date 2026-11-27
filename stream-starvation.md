# 在线配乐两条输入轨道的流饥饿（Stream Starvation）分析

> 分析对象：本仓库 SDL3_mixer（Track API 版本）。所有结论均给出 `文件:行号` 依据。

## 0. 两条输入路径在代码中的对应关系

题目中的两条"在线配乐轨道"分别对应 `MIX_Track` 的两种输入绑定方式（`include/SDL3_mixer/SDL_mixer.h:58-59`）：

| 轨道 | 绑定 API | 轨道字段状态 | 数据来源 |
| --- | --- | --- | --- |
| **轨道 A：直接接收已解码音频流** | `MIX_SetTrackAudioStream()`（`src/SDL_mixer.c:1709`） | `input_audio == NULL`，`input_stream` 指向**应用拥有**的 `SDL_AudioStream`，无 `internal_stream` 参与 | 应用把已解码 PCM（`SDL_PutAudioStreamData`，或在流的 Get 回调中按需喂入）直接推入 |
| **轨道 B：从可读取的音乐数据流解码** | `MIX_SetTrackIOStream()` / `MIX_SetTrackRawIOStream()`（`src/SDL_mixer.c:1751`、`:1781`） | `input_audio != NULL`，`input_stream == internal_stream`（SDL_mixer 拥有），另持有 `io`（应用的 `SDL_IOStream`）与 `decoder_userdata` | 混音时由具体 `MIX_Decoder.decode` 从 `io` 读压缩字节，解码后推入 `internal_stream` |

两条路径在混音线程里汇合于同一个取数回调 **`TrackGetCallback()`**（`src/SDL_mixer.c:333-478`），区别只在取数前是否需要先解码：

```
设备线程
  MixerCallback()                         SDL_mixer.c:538
    └─ SDL_GetAudioStreamData(track->output_stream, ...)   :588   请求一个混音块
         └─ (Get 回调) TrackGetCallback()                   :333
              ├─ 轨道 B：DecodeMore() 循环调 decoder->decode()  :381 → :300-314
              └─ 轨道 A/B：SDL_GetAudioStreamData(input_stream, ...) :383
              └─ SDL_PutAudioStreamData(output_stream, ...)       :435
```

设备每次向 `track->output_stream` 要一个混音块（`additional_amount` 字节，`TrackGetCallback` 的入参），块内样本必须凑齐；凑不齐的部分由 SDL 的 AudioStream 层用**静音补齐**（见第 3 节依据）。

---

## 1. 一次取不到足够样本时，各返回值导致的后果

关键代码在 `TrackGetCallback()` 的循环体（`src/SDL_mixer.c:369-477`）。每个混音块在 `while (state == PLAYING && bytes_remaining > 0)` 中反复取数，一次取数的结果只有三类。

### 1.1 取数结果的判定（`src/SDL_mixer.c:376-389`）

```c
if (track->silence_frames > 0) {
    br = FillSilenceFrames(...);                       // 追加静音阶段
} else if (track->input_stream) {
    if (track->input_audio) {
        DecodeMore(track, bytes_remaining);            // 仅轨道 B：先尽量解码
    }
    br = SDL_GetAudioStreamData(track->input_stream, pcm, bytes_remaining);
}
if (br <= 0) {            // 0 = 没有数据；<0 = 出错
    end_of_audio = true;  // src/SDL_mixer.c:388-389
}
```

`SDL_GetAudioStreamData()` 的契约是"返回实际读到的字节数，可能少于请求量；流空时返回 0，出错返回 -1"（`Xcode/iOS/SDL3.framework/Headers/SDL_audio.h:1589`）。因此"取不到足够样本"要区分**部分返回（0 < br < 请求量）**与**零返回（br == 0）**两种本质不同的情况。

### 1.2 轨道 A（`MIX_SetTrackAudioStream`，已解码 PCM 流）

轨道 A **没有** `input_audio`，所以 `DecodeMore()` 不会被调用（`src/SDL_mixer.c:380-382` 的条件不成立），直接读应用提供的流。

| 本次取数结果 | 代码行为 | 轨道下次是否继续取数 |
| --- | --- | --- |
| **部分返回**（流里还有一点 PCM，`br > 0` 但不够一个块） | 这批帧经 `raw_callback`、淡入淡出处理后 `SDL_PutAudioStreamData` 送入 output_stream（`:428-438`）；`bytes_remaining` 仍 >0，**while 循环立即再读一次**。第二次读通常得到 `br == 0` → 见下一行 | 是。本次回调内立刻重试；后续混音块到来时回调还会再次触发 |
| **零返回 `br == 0`（流暂时为空）+ `halt_when_exhausted == false`** | `end_of_audio=true` → 走到 `:443-475`；因 `input_audio == NULL` 不能循环（`:458`），但 `halt_when_exhausted` 为假时执行 **`break; // done with this track for now, but don't halt the track`**（`:472-473`）。轨道保持 `MIX_STATE_PLAYING` | **是，且从断点接续**。轨道不被标记停止，下一个混音块到来时 `TrackGetCallback` 再次运行，继续从同一流的同一读偏移取数；缺口由 output_stream 填静音（产生可听见的间隙，头文件明确警告：`SDL_mixer.h:1890-1892`） |
| **零返回 `br == 0` + `halt_when_exhausted == true`（默认值，`:2273`、`:1458`）** | `track_stopped=true` → `TrackStopped(track)`（`:470-471`）：状态置 `MIX_STATE_STOPPED`（`:226`），触发 `MIX_TrackStoppedCallback`（`:227-229`） | **否，播放结束**。必须由应用重新 `MIX_PlayTrack()` 才能再发声；流中尚未读走的数据不会被清空（该路径不清 input_stream，只有轨道 B 在 `:445` 清自己的 internal_stream） |
| **`br < 0`（流出错）** | 同样落入 `br <= 0` 分支，按默认 `halt_when_exhausted=true` 停止 | 默认结束；设为 false 时与零返回相同，保留播放状态等下次重试 |
| 配置了 `loops > 0` | 饥饿到达 `:454-466` 时，`!track->input_audio` 成立 → **直接 `track_stopped=true`**（`:458-459`）。头文件亦说明"loops don't mean anything when the input is an AudioStream"（`SDL_mixer.h:1892-1893`） | 流输入不支持循环，不会重新开始 |
| 配置了追加静音 `append_silence_frames` | 数据耗尽后先把负数的 `silence_frames` 转正（`:449-450`），后续块由 `FillSilenceFrames()` 产出静音（`:316-327`），静音耗尽后才按上面的 halt/break 处理 | 静音阶段继续被调度，但不再读应用的流 |

`halt_when_exhausted` 的设计意图写在属性文档里：`true` 适合"有明确结尾的完整音频"，`false` 适合"VoIP 数据包逐滴到达，新数据一到就尽快播"，并明确指出数据断供时**会在混音输出中产生间隙**（`SDL_mixer.h:1877-1894`）。

### 1.3 轨道 B（`MIX_SetTrackIOStream`，边读边解码）

轨道 B 取数前先跑 `DecodeMore()`（`src/SDL_mixer.c:300-314`）：

```c
while (SDL_GetAudioStreamAvailable(track->input_stream) < bytes_needed) {
    if (!track->input_audio->decoder->decode(track->decoder_userdata, track->input_stream)) {
        SDL_FlushAudioStream(track->input_stream);   // 把残余转换结果全部冲出来
        retval = false;
        break;
    }
}
```

每个解码器的 `decode` 回调都把"读不到更多字节"统一映射成**返回 `false`**，SDL_mixer 层面没有"暂时没数据、稍后再试"的第三种返回值：

- RAW 解码器：`SDL_ReadIO` 返回 0（EOF 或短读）即 `return false`（`src/decoder_raw.c:100-104`）；内存缓冲耗尽同理（`:93-95`）。
- drmp3：`drmp3_read_pcm_frames_f32` 返回 0 帧即 `return false; // done decoding`（`src/decoder_drmp3.c:159-169`），其 IO 桥接就是裸 `SDL_ReadIO`（`:66-69`）。
- stb_vorbis：`stb_vorbis_get_frame_float` 取不到帧即 `return false; // EOF`（`src/decoder_stb_vorbis.c:239-241`）。

`DecodeMore` 返回后，无论成功失败都接着 `SDL_GetAudioStreamData(input_stream, ...)`（`:383`），因此后果分两层：

| 情形 | 代码行为 | 轨道下次是否继续取数 |
| --- | --- | --- |
| **解码器仍能产出，但一次没凑齐整个块**（`decode` 返回 true，流中可用量 < 请求量） | `DecodeMore` 循环到可用量足够或解码告一段落才返回；`SDL_GetAudioStreamData` 做一次部分读取，`br > 0`，while 循环再转一圈继续解码/读取（`:369`） | **是，回调内立即继续**，直到凑满 `bytes_remaining` |
| **解码器返回 false，但 internal_stream 里还有已解码/已冲出的残余帧** | `SDL_FlushAudioStream` 强制完成重采样缓冲（`:307`），随后的 `SDL_GetAudioStreamData` 仍可能 `br > 0`：先把残余帧播完，`position` 正常推进（`:437`）；下一圈再读才得到 `br == 0` | 是，先无缝播完残余，再按 EOF 处理 |
| **真正 EOF（`br == 0`）且 `loops_remaining == 0`、无追加静音** | `end_of_audio=true` → `:448-453`：`track_stopped=true`；默认 `halt_when_exhausted=true` → `TrackStopped()`，播放结束并触发停止回调 | **否，播放结束** |
| **真正 EOF 但还有循环次数**（`loops_remaining != 0`） | `:454-466`：正数循环先递减（负数=无限循环不递减，`:455-457`）；调 `decoder->seek(decoder_userdata, loop_start)`（`:461`）。成功则 `track->position = loop_start`（`:464`），while 循环从循环点重新解码——**这就是"重新开始"**；seek 失败则 `track_stopped=true` 放弃（`:462`） | **是，重新开始（seek 回 loop_start）**，不是从断点接续 |
| **EOF 且配置了追加静音** | 先播 `append_silence_frames` 帧静音（`:449-450` → `FillSilenceFrames`），静音耗尽后才停止 | 静音期内继续调度 |
| **EOF 且 `halt_when_exhausted=false`** | 与轨道 A 相同走 `break`（`:472-473`），轨道保持 PLAYING。但注意：进入该分支前 `DecodeMore` 已对 internal_stream 做过 flush（`:307`），且解码器内部状态停在 EOF；下次回调 `DecodeMore` 会再次立刻得到 false——**除非应用在这期间往同一个 `SDL_IOStream` 补充了新字节并使读位置离开 EOF**（该 IOStream 必须可 seek，`SDL_mixer.h:1260-1261`），否则不会自行恢复 | 形式上保留播放资格；实际恢复取决于 IO 字节是否重新变得可读 |

#### 轨道 B 的关键脆弱点：IO 短读被直接判 EOF

`MIX_SetTrackIOStream` 要求输入流**必须可完整 seek**，否则绑定调用直接失败（`SDL_mixer.h:1260-1261`，加载时的 seek 检查在 `src/SDL_mixer.c:1097`）。但解码器对 `SDL_ReadIO` 的短读没有重试约定：RAW 把任何 0 字节读取当 EOF（`decoder_raw.c:102-104`），drmp3/stb_vorbis 经各自库同样把读不足当流结束。也就是说，如果自定义 IOStream 因"数据还在网络传输中"而返回短读/0，**当前混音块就会被判定为乐曲结束**，而不是等待数据。要支持"边下载边播且可恢复"，应用层 IOStream 必须在数据未就绪时阻塞到读满（或内部自行缓存），把网络抖动对解码器呈现为"尚未 EOF"。

### 1.4 两种输入结果对照表

| 结果类别 | 轨道 A（已解码流） | 轨道 B（IOStream 解码） |
| --- | --- | --- |
| 部分数据，块未凑满 | 回调内 while 立即重读，缺口最终由 SDL 填静音 | 回调内 while 立即再 `decode()`；解码多为分帧产出，通常能补齐 |
| 暂时无数据，希望下次继续 | 仅 `halt_when_exhausted=false` 时可行：`break` 保活，断点接续（`SDL_mixer.c:472-473`） | 无原生"稍后重试"语义；`decode` 返回 false 即 EOF。只能靠 `halt_when_exhausted=false` 保活 + 应用在 IO 层补字节 |
| 播放结束 | `halt_when_exhausted=true`（默认）下 `TrackStopped()`（`:470-471`） | 同左；EOF 经 `DecodeMore` 失败 + `br==0` 到达同一分支 |
| 重新开始 | **不支持**：流输入命中循环分支也被强制停止（`:458-459`） | `loops_remaining != 0` 且 `seek()` 成功时回到 `loop_start`（`:461-464`） |
| 出错（`br < 0` / seek 失败 / OOM） | OOM 在 `:355-357` 直接 `TrackStopped`；读错误按 EOF 处理 | seek 失败 `:462` 停止；OOM 同左 |

---

## 2. 按混音块划分的时间线：已解码 / 转换缓冲中 / 真正送入混音的帧

### 2.1 帧在三个阶段之间的流动

以立体声 48 kHz、设备块大小 1024 帧（4096 字节 F32 立体声）为例。帧有三种"身份"，对应三处缓冲：

1. **已解码帧（D）**：已经是 PCM，但还在应用侧或解码器外侧。
   - 轨道 A：应用 `SDL_PutAudioStreamData` 喂入的流（应用拥有的 `input_stream`）。
   - 轨道 B：`decoder->decode()` 刚推入 `track->internal_stream` 的帧（`src/SDL_mixer.c:306`）。
2. **转换缓冲中的帧（C）**：已进入 SDL_AudioStream、等待重采样/格式转换/对齐的帧。`SDL_GetAudioStreamAvailable` 的文档明确说明流会在幕后缓冲，"可用字节数可能比预期低甚至为零，需要 Add more data or flush"（`SDL_audio.h:1607-1609`）。`DecodeMore` 失败时的 `SDL_FlushAudioStream`（`SDL_mixer.c:307`）就是把卡在转换管道里的尾帧强制冲出来。
3. **真正送入混音的帧（M）**：`TrackGetCallback` 从 input_stream 取出、经回调/淡变后 `SDL_PutAudioStreamData` 进 output_stream（`:435`），再由 `MixerCallback` 从 output_stream 取出并累加进 `final_mixbuf`（`:588-617`），最后整块 `SDL_PutAudioStreamData` 给设备（`:645`）的帧。`track->position` 只对 M 帧计数（`:437`）。

### 2.2 正常喂给时的时间线（两条轨道通用）

```
设备块边界:   |←──── 块 N (1024 帧) ────→|←──── 块 N+1 ────→|←──── 块 N+2 ────→|
轨道 A 应用喂流:
  时刻 t0: Put(D: 0..2047) ───────────────→ t2: Put(D: 2048..4095)
流内身份:      [D 0..2047]
  块 N 取数:   Get 1024 → M 0..1023        （剩余 D 1024..2047 留在流里=C）
  块 N+1 取数: Get 1024 → M 1024..2047     （流空）
  块 N+2 取数: Get 1024 → M 2048..3071     （用 t2 喂入的数据；剩 3072..4095 缓着）
混音输出:      |==== M 0..1023 ====|==== M 1024..2047 ====|==== M 2048..3071 ====|
```

每个设备块的触发链固定为：`MixerCallback` 向 output_stream 要块（`SDL_mixer.c:588`）→ output_stream 的 Get 回调 `TrackGetCallback` 按需生产（`:1455` 绑定）→ 生产不足的部分由 SDL AudioStream 以静音补齐（Get 回调契约："The caller will get what's available … regardless of this callback's outcome"，`SDL_audio.h:1884-1887`；头文件对间隙的警告 `SDL_mixer.h:1890-1892`）。

### 2.3 饥饿场景时间线

设网络/生产端在块 N+1 之后断供 2 个块周期，块 N+3 恢复。

#### 轨道 A：`halt_when_exhausted=false`（VoIP 式保活，推荐的在线配乐配置）

```
块        取数时流内内容      TrackGetCallback 结果                    输出块内容
N         D 0..1023          br=1024, M 0..1023                       M 0..1023（真实帧）
N+1       D 1024..1535(半块) br=512 送出 M 1024..1535；再读 br=0      M 1024..1535 + 512 帧静音(间隙 G1)
          → end_of_audio → break（:472-473），轨道仍 PLAYING
N+2       空                 br=0 → break，轨道仍 PLAYING             1024 帧全静音(G2)
N+3       应用恢复 Put(D 1536..2559)  回调正常触发，br=1024           M 1536..2559（真实帧，编号连续）
```

- **恢复后从断点接续**：依据是保活路径只 `break` 不改 `track->position`、不清空应用的流（`src/SDL_mixer.c:472-473`；清流动作 `:445` 仅在 `input_audio` 非空即轨道 B 时执行）。应用流自身维护读偏移，已被取走的帧出队、未取走的帧保留，所以恢复后第一帧自然是 1536，**帧编号不跳变、不重放**；代价是 G1/G2 两段静音间隙（时序上出现空洞，但流位置不丢）。

#### 轨道 A：`halt_when_exhausted=true`（默认）

```
块 N+1: 半块真实帧 + 静音补齐；同次回调内第二次读 br=0
        → TrackStopped()（:471），state=STOPPED，触发 stopped 回调
块 N+2、N+3: 轨道不再被混音（MixerCallback 中 SDL_GetAudioStreamData 取不到东西，
             该轨道对 final_mixbuf 贡献为 0，:588-617）
恢复: 应用必须重新 MIX_PlayTrack()；position 被重置（播放选项 start_pos 对流输入只允许 0，
      src/SDL_mixer.c:2312-2315），即从头/从流当前内容重新开始，而不是自动接续。
```

#### 轨道 B：IOStream 解码（要求 IO 可 seek）

```
块        解码器/IO 状态                    internal_stream → 输出
N         decode() 连续成功                 D→C→M 0..1023
N+1       一次 decode 只产出 512 帧         先 M 1024..1535；while 再转：
          再次 decode 时 SDL_ReadIO=0       DecodeMore 内 decode 返回 false → flush 残余（:307）
          → decode 返回 false（EOF 语义）    再读 input_stream 得 br=0 → end_of_audio
          ├─ 有 loops: seek(loop_start)（:461）成功 → position 回 loop_start，
          │   后续块从循环点重新解码（重新开始，非接续）
          ├─ 无 loops、halt=true（默认）: TrackStopped，结束；块 N+1 余 512 帧静音
          └─ 无 loops、halt=false: break 保活；块 N+1 余 512 帧静音，
              块 N+2 起每块重试 DecodeMore——只要 IO 仍在 EOF 就立刻再次 false
N+3       应用已向同一 IOStream 补字节且读偏移离开 EOF:
          decode() 重新成功 → 从解码器当前 IO 位置继续产出
```

- **恢复后能否接续，分三种依据**：
  1. **走循环（loops）**：不是接续而是**重开**——依据 `decoder->seek(..., loop_start)` 与 `track->position = loop_start`（`src/SDL_mixer.c:461-464`）。RAW 的 seek 直接 `SDL_SeekIO` 并复位 `position`（`src/decoder_raw.c:112-121`）。
  2. **halt=false 且 IO 补数据成功**：解码器对象从未被销毁（`quit_track` 只在换输入/销毁时调用，`src/SDL_mixer.c:1626`、`:1718`），其内部码流位置与 `track->position` 都保留；新字节到达后从**解码器停下的码流断点**继续，已混出的 M 帧不重放。但触发 EOF 的那次块尾部缺口已是静音，无法回填。
  3. **halt=true（默认）**：轨道停止后只能 `MIX_PlayTrack()` 重开；重开经 `init_track`/seek 路径（`:2309`），从 `start_pos`（默认 0）开始，**不能从断点接续**。
- **转换缓冲的尾帧不丢**：EOF 瞬间 `SDL_FlushAudioStream`（`:307`）把重采样管道中卡住的 C 帧冲出，在停止/循环前尽量播完，这是轨道 B 在 EOF 块内仍可能 `br>0` 的原因。

### 2.4 断点接续能力总表

| 配置 | 饥饿期间状态 | 输入恢复后的行为 | 接续/重开依据 |
| --- | --- | --- | --- |
| 轨道 A，`halt_when_exhausted=false` | PLAYING 保活，输出静音间隙 | **自动从断点接续**，帧编号连续 | `break` 保活且不清流、不改 position（`SDL_mixer.c:472-473`）；流读偏移由 SDL_AudioStream 维护 |
| 轨道 A，`halt_when_exhausted=true`（默认） | STOPPED + 停止回调 | 需手动 `MIX_PlayTrack`，从头开始 | `TrackStopped`（`:471`）；流输入 start_pos 强制为 0（`:2312-2315`） |
| 轨道 B，有 loops | PLAYING，立即 seek | **重新开始**于 loop_start | `:454-466`；seek 失败则停止 |
| 轨道 B，无 loops，`halt=false` | PLAYING 保活，每块重试解码 | IO 补字节后从**解码器码流断点**继续；当块静音缺口不回填 | 解码器 userdata 保活到换输入（`:1626`）；短读即 EOF（`decoder_raw.c:102-104` 等） |
| 轨道 B，无 loops，`halt=true`（默认） | STOPPED + 停止回调 | 需手动重开，从 start_pos  seek 后播放 | `:469-471`、`:2309` |

---

## 3. 工程结论与建议

1. **在线配乐要抗断供，轨道 A 必须显式设置 `MIX_PROP_PLAY_HALT_WHEN_EXHAUSTED_BOOLEAN=false`**。默认值 `true` 会把一次流空判定为整首结束（`src/SDL_mixer.c:2273`、`:470-471`）；设为 false 后断供只产生静音间隙并保留断点，这正是头文件描述的 VoIP 滴流模式（`SDL_mixer.h:1883-1892`）。
2. **轨道 B 没有"解码暂时没数据"的返回码**，`decode` 只有 true/false，false 即 EOF（`decoder_raw.c:103`、`decoder_drmp3.c:166`、`decoder_stb_vorbis.c:240`）。网络型 `SDL_IOStream` 必须在自定义 read 中阻塞/缓存到读满，绝不能把"数据还在传输"表现为 0 字节短读，否则会被误判乐曲结束。
3. **循环只对轨道 B 有效**，且依赖 seek 能力（`SDL_mixer.c:458-464`）；轨道 A 即便配置 loops 也会在首次饥饿时停止。
4. **静音缺口不可回填**：output_stream 在 Get 回调产不足时按契约用静音垫满当前块（`SDL_audio.h:1884-1887`），设备块一旦提交即成为过去时；恢复接续保证的是"后续帧编号不丢不重"，不是"补齐过去的缺口"。生产端应保持至少 1–2 个混音块的前瞻缓冲（头文件建议"try to buffer enough data to avoid this"，`SDL_mixer.h:1890-1892`）。
5. 两条路径汇合于 `TrackGetCallback` 同一状态机，差异仅在 `input_audio` 是否为空（`:380`）；排查饥饿问题时优先检查三个量：`br`（`:383`）、`halt_when_exhausted`（`:470-473`）、解码器 `decode` 返回值（`:306`）。
