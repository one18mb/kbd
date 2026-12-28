# 引擎

面向修改 `EngineBridge`、`LibimeEngine`、JNI 或 `engine.cpp` 的开发者。本文描述引擎契约、libime 集成和 A+B 上文/自学习；不包含键盘布局与交互。

代码是唯一事实来源。前端行为见 [behavior.md](behavior.md)。

## 1. 接口

```java
public interface EngineBridge {
    void load(String dataDir, String userDir);
    boolean isReady();
    void setScheme(String scheme);
    void input(char key);
    void backspace();
    State state(int candidateLimit);
    String select(int index);
    void reset();
    void recordText(String text);
    void recordBackspace();
    void saveUserDict();
}
```

```java
State = { String preedit; String[] candidates; int total; }
```

- `dataDir`：只读词典目录，包含 `sc.dict`、`sc.lm`。
- `userDir`：可写目录，保存 `history.bigram` 与 `context.dat`。
- 版本字符串：`kbd-engine 1.5.1 / libime 1.1.17`。

## 2. 生命周期

```text
setScheme(方案)      可先于 load；只记录，不要求引擎就绪
load(dataDir, userDir)  加载词典/模型，恢复历史，创建 PinyinContext
input/backspace/state/select  仅在 ready 时有效
saveUserDict()       保存 UserLanguageModel 与上下文状态；IME 收起或切换时调用
```

- `LibimeEngine` 静态加载 `libkbd_engine.so`；JNI 方法全部转给 `engine.cpp` 的 `Engine`。
- `Engine` 内部有互斥锁；当前由 IME 单线程调用，不承诺多线程并发。
- `load` 失败时 `isReady()` 为 false，错误通过引擎状态暴露给前端。

## 3. 方案

libime 内置 8 种双拼；KBD 只暴露 5 种 26 键双拼，加全拼：

| code | 方案 |
| --- | --- |
| `quanpin` | 全拼（默认） |
| `xiaohe` | 小鹤双拼 |
| `ziranma` | 自然码 |
| `abc` | 智能ABC |
| `zhongwenzhixing` | 中文之星 |
| `gb` | 国标双拼 |

- `setScheme` 更新 `ShuangpinBuiltinProfile`；已加载时重建 `PinyinContext`，清空当前组词，保留跨输入框上文。
- `quanpin` 使用 `setUseShuangpin(false)`；其余方案启用双拼 profile。
- 方案持久化在 `SharedPreferences("kbd")` 的 `scheme`；`KbdIme` 启动时先设置方案再加载词典。

## 4. 输入与候选

```text
input(char)     拼音字母，小写
backspace()     删除一个拼音字母
state(limit)    返回 preedit 与最多 limit 个候选
select(index)   上屏候选，返回本次新增文本
reset()         结束当前组词并清空候选，保留上文
```

- `preedit` 由引擎返回；前端只把空格显示为 `'`，不改引擎内容。
- 组词中删除走 `engine.backspace()`；无组词删除走 `recordBackspace()` + `KEYCODE_DEL`。
- 候选上屏由 `select` 内部记账；英文、符号、转义文本由 `recordText` 记账。
- `select` 返回的是相对上次的增量，前端据此上屏，避免重复提交。

## 5. A+B：自学习与上文

A（自学习）：

- `select` 后若 `ctx_->selected()`，调用 `ctx_->learn()` 写入 `UserLanguageModel`。
- 逐字上屏的未登录组合（如化学名）会主动加入 `PinyinDictionary::UserDict` 并记入 `learnedWords_`，供后续匹配与分词。
- `saveUserDict()` 把模型保存到 `userDir/history.bigram`，上下文状态保存到 `userDir/context.dat`；IME 收起时调用。

B（跨输入框上文）：

- 引擎维护**诚实字符缓冲** `history_`（最多 26 个 UTF-8 字符，含空格、英文、标点），选词按增量字符加入，非候选文本由 `recordText` 逐字加入，`recordBackspace` 裁掉末尾一个字符；每个汉字可附带 2 字节编码拼音。
- 有效上文取末尾**连续汉字**：对这段文本用「静态词典/LM 词表 + 自学习用户词 + 单字兜底」做 Viterbi 分词，按 LM 概率选最优切分（用户词去掉 OOV 惩罚；按 LM 词边界切分，确保传给 libime 的 2 个词都落在真实词上），取最近连续 **2 个词**（理论上限 13×2=26 字）连同编码拼音传给 `PinyinContext::setContextWordsWithPinyin`，对齐 libime 的三元 LM；分词结果按历史变化缓存。
- 同时保留最近 10 字汉字的**字符级窗口**，重排时贪婪使用整段窗口：融合四层加分——用户「上下文后缀 → 词」表、最近上文缓存、窗口内更早 token 的静态 LM 转移分、上文末尾完整 token 与候选首词拼成已知词（跨词边界，如“中”+“华”→“中华”）的组合分；组合词按真实前文 LM 状态打分并保留候选自身拼音/节点代价，权重常量在 `engine.cpp` 顶部，可调。重排前会统一 libime 候选分数口径（首个 nbest 候选含句尾转移，改取末词路径分）。
- `reset` 结束当前组词并保留 `history_`，切换输入框不丢上文。
- `context.dat` 持久化字符缓冲、`learnedWords_` 与上下文词表；重启后恢复，并把用户词重新加入 `UserDict`。

`history_` 保留 26 字是为了覆盖最长 2 词（13×2），字符级重排只使用最近 10 个连续汉字，限制误联想与计算量。分词按 LM 词边界而非最长匹配，避免把“你好”“一台”合成单个低频词，导致 2 词窗口实际只用到 1 个词。

## 6. 数据与构建

- 词典/模型不提交仓库：
  - `third_party/data/dict_sc.txt` → `sc.dict`；
  - `third_party/data/lm_sc.arpa` → `sc.lm`。
- `sh scripts/host-gen-data.sh` 生成上述文件，`sh scripts/sync-assets.sh` 复制到 `android/app/src/main/assets/engine`。
- 首次启动时 `EngineData` 把 assets 解压到应用私有 `files/engine`；用户数据在 `files/engine-user`。
- 引擎静态链接 libime / fcitx5 / zstd，只打包 `arm64-v8a`。
- 宿主联调：`sh scripts/host-selftest.sh`。

## 7. 边界与约束

- 引擎不联网，不申请网络权限；输入内容与自学习数据只在本机。
- 简繁转换不在引擎内，由宿主 `KbdIme` 使用平台 ICU `Hans-Hant` 完成；无转换数据时保持原文。
- 诚实字符缓冲保留 26 字；传给 libime 的上下文最多最近 2 词，字符级重排窗口为最近 10 个连续汉字。
- 性能指标（冷加载、单键延迟、内存、包体）随设备和词典版本变化，不在文档中承诺固定数值。

源码入口：

- [EngineBridge.java](../android/app/src/main/java/com/kbd/ime/EngineBridge.java)
- [LibimeEngine.java](../android/app/src/main/java/com/kbd/ime/LibimeEngine.java)
- [EngineData.java](../android/app/src/main/java/com/kbd/ime/EngineData.java)
- [engine.cpp](../android/engine/src/engine.cpp)
- [KbdIme.java](../android/app/src/main/java/com/kbd/ime/KbdIme.java)
