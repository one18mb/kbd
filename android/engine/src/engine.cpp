#include <jni.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <libime/core/lattice.h>
#include <libime/core/userlanguagemodel.h>
#include <libime/pinyin/pinyincontext.h>
#include <libime/pinyin/pinyindictionary.h>
#include <libime/pinyin/pinyinencoder.h>
#include <libime/pinyin/pinyinime.h>
#include <libime/pinyin/shuangpinprofile.h>

namespace {

/** 诚实字符缓冲：最长词 13 字 × 最近 2 词 = 26 字。 */
constexpr size_t kHistoryChars = 26;
/** 字符级重排窗口：末尾连续汉字最多 10 字。 */
constexpr size_t kContextChars = 10;
/** 每次重排只处理前 K 个候选，控制耗时。 */
constexpr size_t kRerankLimit = 64;
/** 用户上下文词表上限。 */
constexpr size_t kContextTableMax = 4096;

// 重排权重（待调）
constexpr float kUserContextWeight = 0.35f;
constexpr float kContextCacheWeight = 0.12f;
constexpr float kWindowLmWeight = 0.20f;
/** 上文末尾与候选拼成已知词时的词边界加分（如“中”+“华”→“中华”）。 */
constexpr float kComposeWordBonus = 1.8f;

struct CharEntry {
    std::string ch;    // UTF-8 单字
    std::string code;  // 2 字节 libime 编码拼音，可为空
};

struct Token {
    std::string word;
    std::string code;
};

size_t utf8CharLen(uint8_t c) {
    if (c < 0x80) {
        return 1;
    }
    if ((c >> 5) == 0x6) {
        return 2;
    }
    if ((c >> 4) == 0xE) {
        return 3;
    }
    if ((c >> 3) == 0x1E) {
        return 4;
    }
    return 1;
}

std::vector<std::string> splitUtf8(const std::string &text) {
    std::vector<std::string> out;
    for (size_t i = 0; i < text.size();) {
        size_t len = utf8CharLen(static_cast<uint8_t>(text[i]));
        if (i + len > text.size()) {
            len = text.size() - i;
        }
        out.emplace_back(text, i, len);
        i += len;
    }
    return out;
}

size_t utf8Count(const std::string &text) {
    size_t n = 0;
    for (size_t i = 0; i < text.size(); i += utf8CharLen(static_cast<uint8_t>(text[i]))) {
        ++n;
    }
    return n;
}

uint32_t decodeCodepoint(const std::string &ch) {
    if (ch.empty()) {
        return 0;
    }
    const auto *s = reinterpret_cast<const uint8_t *>(ch.data());
    size_t len = utf8CharLen(s[0]);
    if (len == 1) {
        return s[0];
    }
    if (len == 2 && ch.size() >= 2) {
        return ((s[0] & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if (len == 3 && ch.size() >= 3) {
        return ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if (len == 4 && ch.size() >= 4) {
        return ((s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
               ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    return 0;
}

bool isHan(const std::string &ch) {
    uint32_t cp = decodeCodepoint(ch);
    return (cp >= 0x4E00 && cp <= 0x9FFF)
           || (cp >= 0x3400 && cp <= 0x4DBF)
           || (cp >= 0x20000 && cp <= 0x2A6DF)
           || (cp >= 0x2A700 && cp <= 0x2B73F)
           || (cp >= 0x2B740 && cp <= 0x2B81F)
           || (cp >= 0x2B820 && cp <= 0x2CEAF)
           || (cp >= 0xF900 && cp <= 0xFAFF)
           || cp == 0x3007;
}

void writeU32(std::ostream &out, uint32_t v) {
    out.write(reinterpret_cast<const char *>(&v), sizeof(v));
}

bool readU32(std::istream &in, uint32_t &v) {
    return static_cast<bool>(in.read(reinterpret_cast<char *>(&v), sizeof(v)));
}

void writeStr(std::ostream &out, const std::string &s) {
    writeU32(out, static_cast<uint32_t>(s.size()));
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

bool readStr(std::istream &in, std::string &s) {
    uint32_t n = 0;
    if (!readU32(in, n) || n > (1u << 20)) {
        return false;
    }
    s.resize(n);
    return static_cast<bool>(in.read(s.data(), static_cast<std::streamsize>(n)));
}

std::string versionString() {
    return "kbd-engine 1.5.1 / libime 1.1.17";
}

/** libime 1.1.17 内置 8 种双拼；KBD 只暴露 26 键的 5 种，quanpin 不使用 profile。 */
libime::ShuangpinBuiltinProfile builtinProfile(const std::string &scheme) {
    using P = libime::ShuangpinBuiltinProfile;
    if (scheme == "ziranma") {
        return P::Ziranma;
    }
    if (scheme == "abc") {
        return P::ABC;
    }
    if (scheme == "zhongwenzhixing") {
        return P::Zhongwenzhixing;
    }
    if (scheme == "gb") {
        return P::GB;
    }
    return P::Xiaohe;
}

std::string selfTest() {
    using namespace libime;
    struct Item {
        const char *code;
        ShuangpinBuiltinProfile profile;
    };
    const Item items[] = {
            {"xiaohe", ShuangpinBuiltinProfile::Xiaohe},
            {"ziranma", ShuangpinBuiltinProfile::Ziranma},
            {"abc", ShuangpinBuiltinProfile::ABC},
            {"zhongwenzhixing", ShuangpinBuiltinProfile::Zhongwenzhixing},
            {"gb", ShuangpinBuiltinProfile::GB},
    };
    std::ostringstream os;
    os << "libime 已链接\n";
    os << "26 键双拼 5 种 + 全拼 quanpin\n";
    for (const auto &item : items) {
        ShuangpinProfile profile(item.profile);
        os << item.code << "：合法键 " << profile.validInput().size()
           << "，映射 " << profile.table().size() << " 项\n";
    }
    return os.str();
}

/**
 * 引擎实例。所有方法由 JNI 侧在一个互斥锁内调用，暂不假设多线程。
 */
class Engine {
public:
    bool load(const std::string &dir, const std::string &userDir) {
        try {
            auto dict = std::make_unique<libime::PinyinDictionary>();
            dict->load(0, (dir + "/sc.dict").c_str(),
                       libime::PinyinDictFormat::Binary);

            auto lmFile = std::make_shared<libime::StaticLanguageModelFile>(
                (dir + "/sc.lm").c_str());
            auto model = std::make_unique<libime::UserLanguageModel>(lmFile);

            // A：用户自学习（HistoryBigram）落盘文件
            userFile_ = userDir + "/history.bigram";
            contextFile_ = userDir + "/context.dat";
            {
                std::ifstream in(userFile_);
                if (in) {
                    model->load(in);
                }
            }

            ime_ = std::make_unique<libime::PinyinIME>(std::move(dict),
                                                       std::move(model));
            ime_->setShuangpinProfile(std::make_shared<libime::ShuangpinProfile>(
                builtinProfile(scheme_)));

            history_.clear();
            contextTokensDirty_ = true;
            learnedWords_.clear();
            contextWords_.clear();
            loadContext();

            ctx_ = std::make_unique<libime::PinyinContext>(ime_.get());
            ctx_->setUseShuangpin(scheme_ != "quanpin");
            selectedWordCursor_ = 0;
            order_.clear();
            orderDirty_ = true;
            applyContext();   // B：恢复跨输入框的上文
            ready_ = true;
            dirty_ = false;
            error_.clear();
            committed_.clear();
            return true;
        } catch (const std::exception &e) {
            error_ = e.what();
            ready_ = false;
            ctx_.reset();
            ime_.reset();
            return false;
        }
    }

    bool ready() const { return ready_; }

    const std::string &error() const { return error_; }

    void setScheme(const std::string &scheme) {
        scheme_ = scheme;
        if (ready_ && ime_) {
            applyScheme();
        }
    }

    /** 换方案时重建 context；保留上文。 */
    void applyScheme() {
        ime_->setShuangpinProfile(std::make_shared<libime::ShuangpinProfile>(
            builtinProfile(scheme_)));
        ctx_.reset();
        ctx_ = std::make_unique<libime::PinyinContext>(ime_.get());
        ctx_->setUseShuangpin(scheme_ != "quanpin");
        committed_.clear();
        selectedWordCursor_ = 0;
        orderDirty_ = true;
        applyContext();
    }

    bool input(char key) {
        if (!ready_) {
            return false;
        }
        orderDirty_ = true;
        return ctx_->type(std::string(1, key));
    }

    void backspace() {
        if (!ready_) {
            return;
        }
        if (!ctx_->backspace()) {
            return;
        }
        orderDirty_ = true;
        if (ctx_->size() == 0) {
            ctx_->clear();
            committed_.clear();
            selectedWordCursor_ = 0;
        }
    }

    std::string preedit() const {
        return ready_ ? ctx_->preedit() : std::string();
    }

    std::vector<std::string> candidates(int limit) {
        std::vector<std::string> out;
        if (!ready_) {
            return out;
        }
        ensureOrder();
        const auto &list = ctx_->candidates();
        const size_t n = limit > 0 ? static_cast<size_t>(limit) : list.size();
        out.reserve(n < list.size() ? n : list.size());
        for (size_t i = 0; i < order_.size() && i < n; ++i) {
            out.push_back(list[order_[i]].toString());
        }
        return out;
    }

    /** 当前候选总数（不构造字符串）；前端据此按需分页取候选。 */
    int candidateCount() const {
        if (!ready_ || !ctx_) {
            return 0;
        }
        return static_cast<int>(ctx_->candidates().size());
    }

    /**
     * 选中候选，返回本次新增的上屏文本。
     * selectedSentence() 会累积整段组词，因此这里按已上屏前缀做差，避免重复。
     */
    std::string select(int index) {
        if (!ready_) {
            return {};
        }
        ensureOrder();
        const auto &list = ctx_->candidates();
        if (index < 0 || static_cast<size_t>(index) >= order_.size()) {
            return {};
        }
        size_t original = order_[static_cast<size_t>(index)];
        if (original >= list.size()) {
            return {};
        }
        ctx_->select(original);
        orderDirty_ = true;
        std::string sentence = ctx_->selectedSentence();
        std::string delta;
        if (sentence.size() > committed_.size()) {
            delta = sentence.substr(committed_.size());
        }
        committed_ = sentence;

        auto selected = ctx_->selectedWordsWithPinyin();
        if (selectedWordCursor_ > selected.size()) {
            selectedWordCursor_ = selected.size();
        }
        std::vector<libime::HistoryBigram::WordWithCode> newWords;
        for (size_t i = selectedWordCursor_; i < selected.size(); ++i) {
            newWords.push_back(selected[i]);
        }
        selectedWordCursor_ = selected.size();

        if (!delta.empty()) {
            std::string ctx = effectiveHanText();
            appendCommitted(delta, newWords);
            for (const auto &w : newWords) {
                recordContextWord(ctx, w.first);
                ctx = extendHanContext(ctx, w.first);
            }
        }

        if (ctx_->selected()) {
            // A：把「上文 + 本次整段」记进 HistoryBigram
            ctx_->learn();
            captureLearnedWord(selected);
            ctx_->clear();
            committed_.clear();
            selectedWordCursor_ = 0;
            applyContext();
        }
        dirty_ = true;
        return delta;
    }

    void reset() {
        if (ctx_) {
            if (ctx_->selected()) {
                ctx_->learn();
                captureLearnedWord(ctx_->selectedWordsWithPinyin());
            }
            ctx_->clear();
            applyContext();
        }
        committed_.clear();
        selectedWordCursor_ = 0;
        orderDirty_ = true;
    }

    /** 非候选上屏（英文/符号/转义文本）：按字符计入上文。 */
    void recordText(const std::string &text) {
        if (!ready_ || text.empty()) {
            return;
        }
        for (const auto &ch : splitUtf8(text)) {
            history_.push_back({ch, std::string()});
        }
        trimHistory();
        applyContext();
        orderDirty_ = true;
        dirty_ = true;
    }

    /** 已上屏文本被删除：按字符裁掉上文末尾（不关心编辑器实际删了哪个）。 */
    void recordBackspace() {
        if (!ready_ || history_.empty()) {
            return;
        }
        history_.pop_back();
        contextTokensDirty_ = true;
        applyContext();
        orderDirty_ = true;
        dirty_ = true;
    }

    void saveUserDict() {
        if (!ready_ || userFile_.empty()) {
            return;
        }
        {
            std::ofstream out(userFile_);
            if (out) {
                ime_->model()->save(out);
            }
        }
        saveContext();
        dirty_ = false;
    }

private:
    // ---------- 字符缓冲与上下文 ----------

    std::vector<CharEntry> effectiveHanChars() const {
        std::vector<CharEntry> out;
        for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
            if (!isHan(it->ch)) {
                break;
            }
            out.push_back(*it);
            if (out.size() >= kHistoryChars) {
                break;
            }
        }
        std::reverse(out.begin(), out.end());
        return out;
    }

    std::string effectiveHanText() const {
        auto chars = effectiveHanChars();
        size_t start = chars.size() > kContextChars ? chars.size() - kContextChars : 0;
        std::string out;
        for (size_t i = start; i < chars.size(); ++i) {
            out += chars[i].ch;
        }
        return out;
    }

    bool isKnownStatic(const std::string &word) const {
        if (!ime_ || !ime_->model()) {
            return false;
        }
        return ime_->model()->index(word) != ime_->model()->unknown();
    }

    bool isKnownWord(const std::string &word, const std::string &code) const {
        if (learnedWords_.count(word)) {
            return true;
        }
        if (isKnownStatic(word)) {
            return true;
        }
        if (ime_ && ime_->dict() && !code.empty()
                && code.size() == utf8Count(word) * 2) {
            try {
                std::string pinyin = libime::PinyinEncoder::decodeFullPinyin(code);
                if (ime_->dict()->lookupWord(
                        libime::PinyinDictionary::SystemDict, pinyin, word)) {
                    return true;
                }
            } catch (const std::exception &) {
            }
        }
        return false;
    }

    /** 用 LM 对末尾连续汉字做 Viterbi 分词，取概率最高的切分；返回从左到右的 token。 */
    std::vector<Token> segmentHan(const std::vector<CharEntry> &chars) const {
        std::vector<Token> result;
        if (chars.empty()) {
            return result;
        }
        auto fallback = [&]() {
            for (const auto &c : chars) {
                result.push_back({c.ch, c.code.size() == 2 ? c.code : std::string()});
            }
            return result;
        };
        if (!ime_ || !ime_->model()) {
            return fallback();
        }
        auto *model = ime_->model();
        const size_t n = chars.size();

        struct Cand {
            std::string word;
            std::string code;
            size_t end;
            libime::WordIndex idx;
            const libime::WordNode *node = nullptr;
        };
        std::vector<std::vector<Cand>> cands(n);
        std::deque<libime::WordNode> nodePool;
        for (size_t i = 0; i < n; ++i) {
            std::string w;
            std::string code;
            bool allCoded = true;
            size_t maxLen = std::min(n - i, kHistoryChars);
            for (size_t len = 1; len <= maxLen; ++len) {
                const auto &entry = chars[i + len - 1];
                w += entry.ch;
                if (entry.code.size() == 2) {
                    code += entry.code;
                } else {
                    allCoded = false;
                }
                std::string c = allCoded ? code : std::string();
                const auto idx = model->index(w);
                bool known = len == 1 || learnedWords_.count(w)
                             || idx != model->unknown();
                if (!known && !c.empty() && ime_->dict()) {
                    try {
                        std::string pinyin =
                            libime::PinyinEncoder::decodeFullPinyin(c);
                        known = ime_->dict()
                                    ->lookupWord(
                                        libime::PinyinDictionary::SystemDict,
                                        pinyin, w)
                                    .has_value();
                    } catch (const std::exception &) {
                    }
                }
                if (known) {
                    cands[i].push_back({w, c, i + len, idx, nullptr});
                }
            }
        }
        for (auto &vec : cands) {
            for (auto &cand : vec) {
                nodePool.emplace_back(cand.word, cand.idx);
                cand.node = &nodePool.back();
            }
        }

        struct Hyp {
            float score;
            libime::State state;
            std::vector<Token> tokens;
        };
        std::vector<std::vector<Hyp>> dp(n + 1);
        dp[0].push_back({0.0f, model->nullState(), {}});
        constexpr size_t kBeam = 8;
        for (size_t pos = 0; pos < n; ++pos) {
            auto &hyps = dp[pos];
            if (hyps.empty()) {
                continue;
            }
            if (hyps.size() > kBeam) {
                std::stable_sort(hyps.begin(), hyps.end(),
                                 [](const Hyp &a, const Hyp &b) {
                                     return a.score > b.score;
                                 });
                hyps.resize(kBeam);
            }
            for (const auto &cand : cands[pos]) {
                const bool unknown = cand.idx == model->unknown();
                const bool learned = unknown && learnedWords_.count(cand.word);
                for (const auto &h : hyps) {
                    libime::State out;
                    float sc = model->score(h.state, *cand.node, out);
                    if (learned) {
                        // 用户词不在静态 LM 中，去掉 OOV 惩罚，避免被拆成单字。
                        sc -= model->unknownPenalty();
                    }
                    Hyp nh;
                    nh.score = h.score + sc;
                    nh.state = out;
                    nh.tokens = h.tokens;
                    nh.tokens.push_back({cand.word, cand.code});
                    dp[cand.end].push_back(std::move(nh));
                }
            }
        }
        if (dp[n].empty()) {
            return fallback();
        }
        auto best = std::max_element(dp[n].begin(), dp[n].end(),
                                     [](const Hyp &a, const Hyp &b) {
                                         return a.score < b.score;
                                     });
        return best->tokens;
    }

    void applyContext() {
        if (!ctx_) {
            return;
        }
        contextTokens_ = segmentHan(effectiveHanChars());
        contextTokensDirty_ = false;
        std::vector<libime::HistoryBigram::WordWithCode> words;
        size_t start = contextTokens_.size() > 2 ? contextTokens_.size() - 2 : 0;
        for (size_t i = start; i < contextTokens_.size(); ++i) {
            words.emplace_back(contextTokens_[i].word, contextTokens_[i].code);
        }
        ctx_->setContextWordsWithPinyin(words);
        orderDirty_ = true;
    }

    void appendCommitted(const std::string &delta,
                         const std::vector<libime::HistoryBigram::WordWithCode> &words) {
        auto chars = splitUtf8(delta);
        std::vector<std::string> codes;
        codes.reserve(chars.size());
        for (const auto &w : words) {
            auto wc = splitUtf8(w.first);
            if (w.second.size() == wc.size() * 2) {
                for (size_t i = 0; i < wc.size(); ++i) {
                    codes.push_back(w.second.substr(i * 2, 2));
                }
            } else {
                for (size_t i = 0; i < wc.size(); ++i) {
                    codes.push_back(std::string());
                }
            }
        }
        for (size_t i = 0; i < chars.size(); ++i) {
            CharEntry e;
            e.ch = chars[i];
            e.code = i < codes.size() ? codes[i] : std::string();
            history_.push_back(std::move(e));
        }
        trimHistory();
    }

    void trimHistory() {
        while (history_.size() > kHistoryChars) {
            history_.pop_front();
        }
        contextTokensDirty_ = true;
    }

    std::string extendHanContext(const std::string &ctx, const std::string &word) const {
        for (const auto &ch : splitUtf8(word)) {
            if (!isHan(ch)) {
                return std::string();
            }
        }
        auto all = splitUtf8(ctx + word);
        size_t start = all.size() > kContextChars ? all.size() - kContextChars : 0;
        std::string out;
        for (size_t i = start; i < all.size(); ++i) {
            out += all[i];
        }
        return out;
    }

    void captureLearnedWord(const std::vector<libime::HistoryBigram::WordWithCode> &words) {
        if (!ctx_ || !ime_ || !ime_->dict() || words.size() < 2) {
            return;
        }
        std::string word;
        std::string code;
        bool allSingle = true;
        for (const auto &w : words) {
            word += w.first;
            code += w.second;
            if (utf8Count(w.first) != 1) {
                allSingle = false;
            }
        }
        std::string pinyin = ctx_->selectedFullPinyin();
        if (word.empty() || pinyin.empty() || utf8Count(word) < 2) {
            return;
        }
        if (ime_->dict()->lookupWord(libime::PinyinDictionary::UserDict, pinyin, word)) {
            learnedWords_[word] = pinyin;
            return;
        }
        // 逐字上屏的组合（如未登录的化学名）主动收进用户词，供后续匹配与分词。
        if (!allSingle || isKnownStatic(word) || isKnownWord(word, code)) {
            return;
        }
        ime_->dict()->addWord(libime::PinyinDictionary::UserDict, pinyin, word, 0);
        learnedWords_[word] = pinyin;
    }

    // ---------- 用户上下文 → 词 ----------

    void recordContextWord(const std::string &ctx, const std::string &word) {
        if (ctx.empty() || word.empty()) {
            return;
        }
        auto chars = splitUtf8(ctx);
        size_t maxLen = std::min(chars.size(), kContextChars);
        for (size_t len = maxLen; len >= 2; --len) {
            std::string suffix;
            for (size_t i = chars.size() - len; i < chars.size(); ++i) {
                suffix += chars[i];
            }
            std::string key = suffix;
            key.push_back('\x1f');
            key += word;
            auto it = contextWords_.find(key);
            if (it != contextWords_.end()) {
                if (it->second < 9999) {
                    ++it->second;
                }
            } else {
                if (contextWords_.size() >= kContextTableMax) {
                    pruneContextTable();
                }
                contextWords_[key] = 1;
            }
        }
    }

    void pruneContextTable() {
        for (auto it = contextWords_.begin(); it != contextWords_.end();) {
            if (it->second <= 1) {
                it = contextWords_.erase(it);
            } else {
                ++it;
            }
        }
        while (contextWords_.size() >= kContextTableMax && !contextWords_.empty()) {
            contextWords_.erase(contextWords_.begin());
        }
    }

    // ---------- 候选重排 ----------

    void ensureOrder() {
        if (!ready_ || !ctx_ || !ime_ || !ime_->model()) {
            return;
        }
        const auto &list = ctx_->candidates();
        if (!orderDirty_ && order_.size() == list.size()) {
            return;
        }
        order_.resize(list.size());
        for (size_t i = 0; i < order_.size(); ++i) {
            order_[i] = i;
        }
        orderDirty_ = false;
        if (list.size() <= 1) {
            return;
        }
        std::string effText = effectiveHanText();
        if (effText.empty()) {
            return;
        }
        auto effChars = splitUtf8(effText);
        if (contextTokensDirty_) {
            contextTokens_ = segmentHan(effectiveHanChars());
            contextTokensDirty_ = false;
        }
        const auto &allTokens = contextTokens_;

        // 窗口 token：位于最近 kContextChars 字内，且排除最后 2 个（libime 已使用）。
        std::vector<std::string> windowTokens;
        size_t totalChars = 0;
        for (const auto &t : allTokens) {
            totalChars += utf8Count(t.word);
        }
        size_t skip = totalChars > kContextChars ? totalChars - kContextChars : 0;
        size_t pos = 0;
        for (size_t i = 0; i < allTokens.size(); ++i) {
            size_t len = utf8Count(allTokens[i].word);
            bool inWindow = (pos + len) > skip;
            if (inWindow && i + 2 < allTokens.size()) {
                windowTokens.push_back(allTokens[i].word);
            }
            pos += len;
        }

        std::deque<libime::WordNode> tokenNodes;
        std::vector<libime::State> tokenStates;
        libime::State nullState = ime_->model()->nullState();
        for (const auto &tok : windowTokens) {
            tokenNodes.emplace_back(tok, ime_->model()->index(tok));
        }
        for (auto &node : tokenNodes) {
            libime::State s;
            ime_->model()->score(nullState, node, s);
            tokenStates.push_back(s);
        }

        // 各 token 边界处的 LM 状态，供组合词按真实前文打分。
        // UserLanguageModel 的 State 内部保存 WordNode 指针，节点需存活到使用结束。
        std::deque<libime::WordNode> prefixNodes;
        std::vector<libime::State> prefixStates;
        if (!allTokens.empty()) {
            prefixStates.reserve(allTokens.size() + 1);
            prefixStates.push_back(nullState);
            for (const auto &tok : allTokens) {
                prefixNodes.emplace_back(tok.word, ime_->model()->index(tok.word));
                libime::State out;
                ime_->model()->score(prefixStates.back(), prefixNodes.back(),
                                     out);
                prefixStates.push_back(out);
            }
        }

        struct Scored {
            size_t index;
            float score;
        };
        size_t rerankN = std::min(list.size(), kRerankLimit);
        std::vector<Scored> scored;
        scored.reserve(rerankN);
        const libime::State ctxState = ctx_->state();
        for (size_t i = 0; i < rerankN; ++i) {
            const auto &cand = list[i];
            const auto &sent = cand.sentence();
            std::string first = sent.empty() ? std::string() : sent.front()->word();
            // libime 的首个 nbest 候选分数含句尾 </s> 转移，其余候选不含；
            // 直接混用会把首选压到末尾，统一取最后一个词的路径分。
            float base = (i == 0 && !sent.empty()) ? sent.back()->score()
                                                   : cand.score();
            float merged = composedWordScore(first, prefixStates);
            if (merged > -std::numeric_limits<float>::infinity()) {
                // 保留候选自身的拼音/节点代价，只替换 LM 部分。
                float lm = 0.0f;
                libime::State st = ctxState;
                for (const auto *node : sent) {
                    libime::State out;
                    lm += ime_->model()->score(st, *node, out);
                    st = out;
                }
                base = std::max(base, merged + (base - lm) + kComposeWordBonus);
            }
            float score = base;
            score += userContextBonus(first, effChars);
            score += cacheBonus(first, effText);
            score += windowLmBonus(first, nullState, tokenStates);
            scored.push_back({i, score});
        }
        std::stable_sort(scored.begin(), scored.end(),
                         [](const Scored &a, const Scored &b) {
                             if (a.score != b.score) {
                                 return a.score > b.score;
                             }
                             return a.index < b.index;
                         });
        for (size_t i = 0; i < scored.size(); ++i) {
            order_[i] = scored[i].index;
        }
    }

    float userContextBonus(const std::string &word,
                           const std::vector<std::string> &effChars) const {
        if (word.empty() || effChars.size() < 2) {
            return 0.0f;
        }
        size_t maxLen = std::min(effChars.size(), kContextChars);
        for (size_t len = maxLen; len >= 2; --len) {
            std::string suffix;
            for (size_t i = effChars.size() - len; i < effChars.size(); ++i) {
                suffix += effChars[i];
            }
            std::string key = suffix;
            key.push_back('\x1f');
            key += word;
            auto it = contextWords_.find(key);
            if (it != contextWords_.end() && it->second > 0) {
                float weight = 0.5f + 0.5f * static_cast<float>(len) /
                                          static_cast<float>(kContextChars);
                return kUserContextWeight * std::log10(1.0f + it->second) * weight;
            }
        }
        return 0.0f;
    }

    float cacheBonus(const std::string &word, const std::string &effText) const {
        if (word.empty() || effText.empty()) {
            return 0.0f;
        }
        return effText.find(word) != std::string::npos ? kContextCacheWeight : 0.0f;
    }

    /** 上文末尾若干完整 token + 候选词若组成已知词，按真实前文的 LM 分返回组合词分。 */
    float composedWordScore(const std::string &word,
                            const std::vector<libime::State> &prefixStates) const {
        const float none = -std::numeric_limits<float>::infinity();
        if (word.empty() || contextTokens_.empty() || !ime_ || !ime_->model()
                || prefixStates.size() != contextTokens_.size() + 1) {
            return none;
        }
        auto *model = ime_->model();
        float best = none;
        size_t charCount = 0;
        for (size_t s = contextTokens_.size(); s > 0; --s) {
            const size_t idx = s - 1;
            charCount += utf8Count(contextTokens_[idx].word);
            if (charCount > kContextChars) {
                break;
            }
            std::string suffix;
            for (size_t i = idx; i < contextTokens_.size(); ++i) {
                suffix += contextTokens_[i].word;
            }
            std::string composed = suffix + word;
            if (!isKnownStatic(composed) && !learnedWords_.count(composed)) {
                continue;
            }
            const auto widx = model->index(composed);
            libime::State out;
            float sc = model->score(prefixStates[idx],
                                    libime::WordNode(composed, widx), out);
            if (widx == model->unknown() && learnedWords_.count(composed)) {
                sc -= model->unknownPenalty();
            }
            if (sc > best) {
                best = sc;
            }
        }
        return best;
    }

    float windowLmBonus(const std::string &word, const libime::State &nullState,
                        const std::vector<libime::State> &tokenStates) const {
        if (word.empty() || tokenStates.empty() || !ime_ || !ime_->model()) {
            return 0.0f;
        }
        auto *model = ime_->model();
        libime::WordNode wordNode(word, model->index(word));
        libime::State out;
        float base = model->score(nullState, wordNode, out);
        float sum = 0.0f;
        size_t n = tokenStates.size();
        for (size_t i = 0; i < n; ++i) {
            float sc = model->score(tokenStates[i], wordNode, out);
            float delta = sc - base;
            if (delta > 0.0f) {
                float weight = 0.5f + 0.5f * static_cast<float>(i + 1) /
                                          static_cast<float>(n);
                sum += delta * weight;
            }
        }
        return kWindowLmWeight * sum;
    }

    // ---------- 持久化 ----------

    void saveContext() const {
        if (contextFile_.empty()) {
            return;
        }
        std::ofstream out(contextFile_, std::ios::binary);
        if (!out) {
            return;
        }
        const char magic[] = "KBDCTX2";
        out.write(magic, 7);
        writeU32(out, 1);
        writeU32(out, static_cast<uint32_t>(history_.size()));
        for (const auto &e : history_) {
            writeStr(out, e.ch);
            writeStr(out, e.code);
        }
        writeU32(out, static_cast<uint32_t>(learnedWords_.size()));
        for (const auto &kv : learnedWords_) {
            writeStr(out, kv.first);
            writeStr(out, kv.second);
        }
        writeU32(out, static_cast<uint32_t>(contextWords_.size()));
        for (const auto &kv : contextWords_) {
            const std::string &key = kv.first;
            auto sep = key.find('\x1f');
            std::string suffix = sep == std::string::npos ? key : key.substr(0, sep);
            std::string word = sep == std::string::npos ? std::string() : key.substr(sep + 1);
            writeStr(out, suffix);
            writeStr(out, word);
            writeU32(out, static_cast<uint32_t>(kv.second));
        }
    }

    void loadContext() {
        if (contextFile_.empty()) {
            return;
        }
        std::ifstream in(contextFile_, std::ios::binary);
        if (!in) {
            return;
        }
        char magic[7];
        if (!in.read(magic, 7) || std::string(magic, 7) != "KBDCTX2") {
            return;
        }
        uint32_t ver = 0;
        if (!readU32(in, ver) || ver != 1) {
            return;
        }
        uint32_t n = 0;
        if (!readU32(in, n) || n > kHistoryChars * 4) {
            return;
        }
        history_.clear();
        contextTokensDirty_ = true;
        for (uint32_t i = 0; i < n; ++i) {
            CharEntry e;
            if (!readStr(in, e.ch) || !readStr(in, e.code)) {
                return;
            }
            history_.push_back(std::move(e));
        }
        trimHistory();
        uint32_t lw = 0;
        if (!readU32(in, lw) || lw > 100000) {
            return;
        }
        learnedWords_.clear();
        for (uint32_t i = 0; i < lw; ++i) {
            std::string w;
            std::string py;
            if (!readStr(in, w) || !readStr(in, py)) {
                return;
            }
            learnedWords_[w] = py;
            if (ime_ && ime_->dict() && !w.empty() && !py.empty()) {
                try {
                    ime_->dict()->addWord(libime::PinyinDictionary::UserDict, py, w, 0);
                } catch (const std::exception &) {
                }
            }
        }
        uint32_t cw = 0;
        if (!readU32(in, cw) || cw > kContextTableMax) {
            return;
        }
        contextWords_.clear();
        for (uint32_t i = 0; i < cw; ++i) {
            std::string suffix;
            std::string word;
            uint32_t count = 0;
            if (!readStr(in, suffix) || !readStr(in, word) || !readU32(in, count)) {
                return;
            }
            std::string key = suffix;
            key.push_back('\x1f');
            key += word;
            contextWords_[key] = static_cast<int>(count);
        }
    }

    std::unique_ptr<libime::PinyinIME> ime_;
    std::unique_ptr<libime::PinyinContext> ctx_;
    /** 诚实字符缓冲（最近 kHistoryChars 个 Unicode 字符，含非汉字）。 */
    std::deque<CharEntry> history_;
    /** 自学习用户词：词 → 全拼（带 ' 分隔），用于分词与重启恢复 UserDict。 */
    std::unordered_map<std::string, std::string> learnedWords_;
    /** 用户上下文→词表：key = 上文后缀 + '\x1f' + 词。 */
    std::unordered_map<std::string, int> contextWords_;
    /** 有效上文的 LM 分词缓存。 */
    std::vector<Token> contextTokens_;
    bool contextTokensDirty_ = true;
    /** 重排后的候选索引（映射回 libime 原始候选）。 */
    std::vector<size_t> order_;
    bool orderDirty_ = true;
    /** 当前组词中已处理的 selectedWordsWithPinyin 数量。 */
    size_t selectedWordCursor_ = 0;
    std::string userFile_;
    std::string contextFile_;
    bool ready_ = false;
    bool dirty_ = false;
    std::string scheme_ = "quanpin";
    std::string error_;
    /** 当前组词内已上屏的前缀，用于计算 select 的增量。 */
    std::string committed_;
};

Engine &engine() {
    static Engine instance;
    return instance;
}

std::mutex &engineMutex() {
    static std::mutex mutex;
    return mutex;
}

jstring newString(JNIEnv *env, const std::string &s) {
    return env->NewStringUTF(s.c_str());
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_kbd_ime_LibimeEngine_nativeVersion(JNIEnv *env, jclass) {
    return newString(env, versionString());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_kbd_ime_LibimeEngine_nativeSelfTest(JNIEnv *env, jclass) {
    return newString(env, selfTest());
}

extern "C" JNIEXPORT void JNICALL
Java_com_kbd_ime_LibimeEngine_nativeLoad(JNIEnv *env, jclass, jstring dir,
                                         jstring userDir) {
    const char *chars = env->GetStringUTFChars(dir, nullptr);
    std::string path = chars ? chars : "";
    env->ReleaseStringUTFChars(dir, chars);
    const char *userChars = env->GetStringUTFChars(userDir, nullptr);
    std::string userPath = userChars ? userChars : "";
    env->ReleaseStringUTFChars(userDir, userChars);

    std::lock_guard<std::mutex> lock(engineMutex());
    if (!engine().load(path, userPath)) {
        jclass ex = env->FindClass("java/lang/IllegalStateException");
        if (ex) {
            env->ThrowNew(ex, engine().error().c_str());
        }
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_kbd_ime_LibimeEngine_nativeIsReady(JNIEnv *, jclass) {
    std::lock_guard<std::mutex> lock(engineMutex());
    return engine().ready() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_kbd_ime_LibimeEngine_nativeSetScheme(JNIEnv *env, jclass,
                                              jstring scheme) {
    const char *chars = env->GetStringUTFChars(scheme, nullptr);
    std::string value = chars ? chars : "quanpin";
    env->ReleaseStringUTFChars(scheme, chars);
    std::lock_guard<std::mutex> lock(engineMutex());
    engine().setScheme(value);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_kbd_ime_LibimeEngine_nativeInput(JNIEnv *, jclass, jchar key) {
    std::lock_guard<std::mutex> lock(engineMutex());
    return engine().input(static_cast<char>(key)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_kbd_ime_LibimeEngine_nativeBackspace(JNIEnv *, jclass) {
    std::lock_guard<std::mutex> lock(engineMutex());
    engine().backspace();
}

extern "C" JNIEXPORT jobject JNICALL
Java_com_kbd_ime_LibimeEngine_nativeState(JNIEnv *env, jclass, jint limit) {
    std::lock_guard<std::mutex> lock(engineMutex());
    std::string preedit = engine().preedit();
    std::vector<std::string> list = engine().candidates(limit);
    int total = engine().candidateCount();

    jclass stringClass = env->FindClass("java/lang/String");
    jobjectArray array = env->NewObjectArray(
        static_cast<jsize>(list.size()), stringClass, nullptr);
    for (size_t i = 0; i < list.size(); ++i) {
        jstring item = newString(env, list[i]);
        env->SetObjectArrayElement(array, static_cast<jsize>(i), item);
        env->DeleteLocalRef(item);
    }

    jclass stateClass = env->FindClass("com/kbd/ime/EngineBridge$State");
    jmethodID ctor = env->GetMethodID(stateClass, "<init>",
                                      "(Ljava/lang/String;[Ljava/lang/String;I)V");
    jstring pre = newString(env, preedit);
    jobject state = env->NewObject(stateClass, ctor, pre, array,
                                   static_cast<jint>(total));
    env->DeleteLocalRef(pre);
    env->DeleteLocalRef(array);
    return state;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_kbd_ime_LibimeEngine_nativeSelect(JNIEnv *env, jclass, jint index) {
    std::lock_guard<std::mutex> lock(engineMutex());
    return newString(env, engine().select(index));
}

extern "C" JNIEXPORT void JNICALL
Java_com_kbd_ime_LibimeEngine_nativeReset(JNIEnv *, jclass) {
    std::lock_guard<std::mutex> lock(engineMutex());
    engine().reset();
}

extern "C" JNIEXPORT void JNICALL
Java_com_kbd_ime_LibimeEngine_nativeRecordText(JNIEnv *env, jclass,
                                               jstring text) {
    const char *chars = env->GetStringUTFChars(text, nullptr);
    std::string value = chars ? chars : "";
    env->ReleaseStringUTFChars(text, chars);
    std::lock_guard<std::mutex> lock(engineMutex());
    engine().recordText(value);
}

extern "C" JNIEXPORT void JNICALL
Java_com_kbd_ime_LibimeEngine_nativeRecordBackspace(JNIEnv *, jclass) {
    std::lock_guard<std::mutex> lock(engineMutex());
    engine().recordBackspace();
}

extern "C" JNIEXPORT void JNICALL
Java_com_kbd_ime_LibimeEngine_nativeSaveUserDict(JNIEnv *, jclass) {
    std::lock_guard<std::mutex> lock(engineMutex());
    engine().saveUserDict();
}
