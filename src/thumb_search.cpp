#include "thumb_search.h"
#include "logger.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <oleauto.h>
#include <shlwapi.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace mm {

// 1. Helpers: Halfwidth Katakana, Kanji Detection & MS-IME COM Interface
namespace {

wchar_t HalfwidthKatakanaToFullwidth(wchar_t c) {
    static constexpr wchar_t kMap[0xFF9D - 0xFF66 + 1] = {
        0x30F2,
        0x30A1, 0x30A3, 0x30A5, 0x30A7, 0x30A9,
        0x30E3, 0x30E5, 0x30E7, 0x30C3, 0x30FC,
        0x30A2, 0x30A4, 0x30A6, 0x30A8, 0x30AA,
        0x30AB, 0x30AD, 0x30AF, 0x30B1, 0x30B3,
        0x30B5, 0x30B7, 0x30B9, 0x30BB, 0x30BD,
        0x30BF, 0x30C1, 0x30C4, 0x30C6, 0x30C8,
        0x30CA, 0x30CB, 0x30CC, 0x30CD, 0x30CE,
        0x30CF, 0x30D2, 0x30D5, 0x30D8, 0x30DB,
        0x30DE, 0x30DF, 0x30E0, 0x30E1, 0x30E2,
        0x30E4, 0x30E6, 0x30E8,
        0x30E9, 0x30EA, 0x30EB, 0x30EC, 0x30ED,
        0x30EF, 0x30F3
    };
    if (c >= 0xFF66 && c <= 0xFF9D) return kMap[c - 0xFF66];
    return c;
}

bool HasAsciiAlphaW(std::wstring_view s) {
    for (wchar_t c : s) {
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z')) return true;
    }
    return false;
}

bool HasHiraganaOrKatakanaW(std::wstring_view s) {
    for (wchar_t c : s) {
        if ((c >= 0x3041 && c <= 0x3096) || (c >= 0x30A1 && c <= 0x30F6)) return true;
    }
    return false;
}

// Verified MS-IME IFELanguage COM IID & vtable layout (msime.h):
//   0..2 IUnknown, 3 Open, 4 Close, 5 GetJMorphResult, 6 GetConversionModeCaps, 7 GetPhonetic, 8 GetConversion
const IID kIID_IFELanguage =
    {0x019f7152, 0xe6db, 0x11d0, {0x83, 0xc3, 0x00, 0xc0, 0x4f, 0xdd, 0xb8, 0x2e}};

struct IFE_Lang : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Open() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetJMorphResult(DWORD, DWORD, INT, const WCHAR*, DWORD*, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConversionModeCaps(DWORD*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPhonetic(BSTR, LONG, LONG, BSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConversion(BSTR, LONG, LONG, BSTR*) = 0;
};

IFE_Lang* CreateAndOpenJpIme() {
    CLSID clsid{};
    if (FAILED(CLSIDFromProgID(L"MSIME.Japan", &clsid))) return nullptr;
    IFE_Lang* fe = nullptr;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER,
                                kIID_IFELanguage, (void**)&fe)) || !fe) {
        return nullptr;
    }
    if (FAILED(fe->Open())) {
        fe->Release();
        return nullptr;
    }
    return fe;
}

bool CallGetPhonetic(IFE_Lang* fe, const std::wstring& input, std::wstring& out) {
    out.clear();
    if (!fe || input.empty()) return false;
    BSTR in = SysAllocStringLen(input.data(), (UINT)input.size());
    if (!in) return false;
    BSTR res = nullptr;
    // IFELanguage::GetPhonetic start index is 1-based; length -1 converts whole string.
    HRESULT hr = fe->GetPhonetic(in, 1, -1, &res);
    SysFreeString(in);
    if (FAILED(hr) || !res) {
        if (res) SysFreeString(res);
        return false;
    }
    out.assign(res, SysStringLen(res));
    SysFreeString(res);
    return !out.empty();
}

bool IsAsciiVowel(wchar_t c) {
    return c == L'a' || c == L'i' || c == L'u' || c == L'e' || c == L'o';
}

bool IsAsciiConsonantForSokuon(wchar_t c) {
    return (c >= L'a' && c <= L'z') && !IsAsciiVowel(c) && c != L'n' && c != L'y' && c != L'w';
}

struct KanaPair { const wchar_t* romaji; const wchar_t* hira; };

// Ordered longest-first for greedy matching in RomajiToHiraganaW.
constexpr KanaPair kRomajiTable[] = {
    // 3-char digraphs & Hepburn/Kunrei variants
    {L"sha", L"\u3057\u3083"}, {L"sya", L"\u3057\u3083"},
    {L"shi", L"\u3057"},       {L"shu", L"\u3057\u3085"}, {L"syu", L"\u3057\u3085"},
    {L"she", L"\u3057\u3047"}, {L"sho", L"\u3057\u3087"}, {L"syo", L"\u3057\u3087"},
    {L"cha", L"\u3061\u3083"}, {L"cya", L"\u3061\u3083"}, {L"tya", L"\u3061\u3083"},
    {L"chi", L"\u3061"},       {L"chu", L"\u3061\u3085"}, {L"cyu", L"\u3061\u3085"}, {L"tyu", L"\u3061\u3085"},
    {L"che", L"\u3061\u3047"}, {L"cho", L"\u3061\u3087"}, {L"cyo", L"\u3061\u3087"}, {L"tyo", L"\u3061\u3087"},
    {L"tsu", L"\u3064"},
    {L"jya", L"\u3058\u3083"}, {L"zya", L"\u3058\u3083"},
    {L"jyu", L"\u3058\u3085"}, {L"zyu", L"\u3058\u3085"},
    {L"jyo", L"\u3058\u3087"}, {L"zyo", L"\u3058\u3087"},
    {L"dya", L"\u3062\u3083"}, {L"dyu", L"\u3062\u3085"}, {L"dyo", L"\u3062\u3087"},
    {L"kya", L"\u304D\u3083"}, {L"kyu", L"\u304D\u3085"}, {L"kyo", L"\u304D\u3087"},
    {L"gya", L"\u304E\u3083"}, {L"gyu", L"\u304E\u3085"}, {L"gyo", L"\u304E\u3087"},
    {L"nya", L"\u306B\u3083"}, {L"nyu", L"\u306B\u3085"}, {L"nyo", L"\u306B\u3087"},
    {L"hya", L"\u3072\u3083"}, {L"hyu", L"\u3072\u3085"}, {L"hyo", L"\u3072\u3087"},
    {L"bya", L"\u3073\u3083"}, {L"byu", L"\u3073\u3085"}, {L"byo", L"\u3073\u3087"},
    {L"pya", L"\u3074\u3083"}, {L"pyu", L"\u3074\u3085"}, {L"pyo", L"\u3074\u3087"},
    {L"mya", L"\u307F\u3083"}, {L"myu", L"\u307F\u3085"}, {L"myo", L"\u307F\u3087"},
    {L"rya", L"\u308A\u3083"}, {L"ryu", L"\u308A\u3085"}, {L"ryo", L"\u308A\u3087"},
    {L"fya", L"\u3075\u3083"}, {L"fyu", L"\u3075\u3085"}, {L"fyo", L"\u3075\u3087"},
    {L"thi", L"\u3066\u3043"}, {L"dhi", L"\u3067\u3043"},
    {L"tsa", L"\u3064\u3041"}, {L"tsi", L"\u3064\u3043"}, {L"tse", L"\u3064\u3047"}, {L"tso", L"\u3064\u3049"},
    // 2-char kana
    {L"ka", L"\u304B"}, {L"ki", L"\u304D"}, {L"ku", L"\u304F"}, {L"ke", L"\u3051"}, {L"ko", L"\u3053"},
    {L"ga", L"\u304C"}, {L"gi", L"\u304E"}, {L"gu", L"\u3050"}, {L"ge", L"\u3052"}, {L"go", L"\u3054"},
    {L"sa", L"\u3055"}, {L"si", L"\u3057"}, {L"su", L"\u3059"}, {L"se", L"\u305B"}, {L"so", L"\u305D"},
    {L"za", L"\u3056"}, {L"zi", L"\u3058"}, {L"zu", L"\u305A"}, {L"ze", L"\u305C"}, {L"zo", L"\u305E"},
    {L"ja", L"\u3058\u3083"}, {L"ji", L"\u3058"}, {L"ju", L"\u3058\u3085"}, {L"je", L"\u3058\u3047"}, {L"jo", L"\u3058\u3087"},
    {L"ta", L"\u305F"}, {L"ti", L"\u3061"}, {L"tu", L"\u3064"}, {L"te", L"\u3066"}, {L"to", L"\u3068"},
    {L"da", L"\u3060"}, {L"di", L"\u3062"}, {L"du", L"\u3065"}, {L"de", L"\u3067"}, {L"do", L"\u3069"},
    {L"na", L"\u306A"}, {L"ni", L"\u306B"}, {L"nu", L"\u306C"}, {L"ne", L"\u306D"}, {L"no", L"\u306E"},
    {L"ha", L"\u306F"}, {L"hi", L"\u3072"}, {L"hu", L"\u3075"}, {L"he", L"\u3078"}, {L"ho", L"\u307B"},
    {L"fa", L"\u3075\u3041"}, {L"fi", L"\u3075\u3043"}, {L"fu", L"\u3075"}, {L"fe", L"\u3075\u3047"}, {L"fo", L"\u3075\u3049"},
    {L"ba", L"\u3070"}, {L"bi", L"\u3073"}, {L"bu", L"\u3076"}, {L"be", L"\u3079"}, {L"bo", L"\u307C"},
    {L"pa", L"\u3071"}, {L"pi", L"\u3074"}, {L"pu", L"\u3077"}, {L"pe", L"\u307A"}, {L"po", L"\u307D"},
    {L"ma", L"\u307E"}, {L"mi", L"\u307F"}, {L"mu", L"\u3080"}, {L"me", L"\u3081"}, {L"mo", L"\u3082"},
    {L"ya", L"\u3084"}, {L"yu", L"\u3086"}, {L"yo", L"\u3088"},
    {L"ra", L"\u3089"}, {L"ri", L"\u308A"}, {L"ru", L"\u308B"}, {L"re", L"\u308C"}, {L"ro", L"\u308D"},
    {L"la", L"\u3089"}, {L"li", L"\u308A"}, {L"lu", L"\u308B"}, {L"le", L"\u308C"}, {L"lo", L"\u308D"},
    {L"wa", L"\u308F"}, {L"wi", L"\u3090"}, {L"we", L"\u3091"}, {L"wo", L"\u3092"},
    {L"va", L"\u3094\u3041"}, {L"vi", L"\u3094\u3043"}, {L"vu", L"\u3094"}, {L"ve", L"\u3094\u3047"}, {L"vo", L"\u3094\u3049"},
    {L"xa", L"\u3041"}, {L"xi", L"\u3043"}, {L"xu", L"\u3045"}, {L"xe", L"\u3047"}, {L"xo", L"\u3049"},
    {L"nn", L"\u3093"}, {L"n'", L"\u3093"},
    // 1-char vowels
    {L"a", L"\u3042"}, {L"i", L"\u3044"}, {L"u", L"\u3046"}, {L"e", L"\u3048"}, {L"o", L"\u304A"},
};

const wchar_t* SingleHiraganaToRomaji(wchar_t c) {
    switch (c) {
        case 0x3041: return L"a";  case 0x3042: return L"a";
        case 0x3043: return L"i";  case 0x3044: return L"i";
        case 0x3045: return L"u";  case 0x3046: return L"u";
        case 0x3047: return L"e";  case 0x3048: return L"e";
        case 0x3049: return L"o";  case 0x304A: return L"o";
        case 0x304B: return L"ka"; case 0x304C: return L"ga";
        case 0x304D: return L"ki"; case 0x304E: return L"gi";
        case 0x304F: return L"ku"; case 0x3050: return L"gu";
        case 0x3051: return L"ke"; case 0x3052: return L"ge";
        case 0x3053: return L"ko"; case 0x3054: return L"go";
        case 0x3055: return L"sa"; case 0x3056: return L"za";
        case 0x3057: return L"shi";case 0x3058: return L"ji";
        case 0x3059: return L"su"; case 0x305A: return L"zu";
        case 0x305B: return L"se"; case 0x305C: return L"ze";
        case 0x305D: return L"so"; case 0x305E: return L"zo";
        case 0x305F: return L"ta"; case 0x3060: return L"da";
        case 0x3061: return L"chi";case 0x3062: return L"ji";
        case 0x3064: return L"tsu";case 0x3065: return L"zu";
        case 0x3066: return L"te"; case 0x3067: return L"de";
        case 0x3068: return L"to"; case 0x3069: return L"do";
        case 0x306A: return L"na"; case 0x306B: return L"ni";
        case 0x306C: return L"nu"; case 0x306D: return L"ne";
        case 0x306E: return L"no";
        case 0x306F: return L"ha"; case 0x3070: return L"ba"; case 0x3071: return L"pa";
        case 0x3072: return L"hi"; case 0x3073: return L"bi"; case 0x3074: return L"pi";
        case 0x3075: return L"fu"; case 0x3076: return L"bu"; case 0x3077: return L"pu";
        case 0x3078: return L"he"; case 0x3079: return L"be"; case 0x307A: return L"pe";
        case 0x307B: return L"ho"; case 0x307C: return L"bo"; case 0x307D: return L"po";
        case 0x307E: return L"ma"; case 0x307F: return L"mi";
        case 0x3080: return L"mu"; case 0x3081: return L"me";
        case 0x3082: return L"mo";
        case 0x3083: return L"ya"; case 0x3084: return L"ya";
        case 0x3085: return L"yu"; case 0x3086: return L"yu";
        case 0x3087: return L"yo"; case 0x3088: return L"yo";
        case 0x3089: return L"ra"; case 0x308A: return L"ri";
        case 0x308B: return L"ru"; case 0x308C: return L"re";
        case 0x308D: return L"ro";
        case 0x308E: return L"wa"; case 0x308F: return L"wa";
        case 0x3090: return L"i";  case 0x3091: return L"e";
        case 0x3092: return L"o";  case 0x3093: return L"n";
        case 0x3094: return L"vu";
        default: return nullptr;
    }
}

const wchar_t* DigraphHiraganaToRomaji(wchar_t a, wchar_t b) {
    if (b == 0x3083) { // ゃ
        switch (a) {
            case 0x304D: return L"kya"; case 0x304E: return L"gya";
            case 0x3057: return L"sha"; case 0x3058: return L"ja";
            case 0x3061: return L"cha"; case 0x3062: return L"ja";
            case 0x306B: return L"nya"; case 0x3072: return L"hya";
            case 0x3073: return L"bya"; case 0x3074: return L"pya";
            case 0x307F: return L"mya"; case 0x308A: return L"rya";
            case 0x3075: return L"fya";
        }
    } else if (b == 0x3085) { // ゅ
        switch (a) {
            case 0x304D: return L"kyu"; case 0x304E: return L"gyu";
            case 0x3057: return L"shu"; case 0x3058: return L"ju";
            case 0x3061: return L"chu"; case 0x3062: return L"ju";
            case 0x306B: return L"nyu"; case 0x3072: return L"hyu";
            case 0x3073: return L"byu"; case 0x3074: return L"pyu";
            case 0x307F: return L"myu"; case 0x308A: return L"ryu";
            case 0x3075: return L"fyu";
        }
    } else if (b == 0x3087) { // ょ
        switch (a) {
            case 0x304D: return L"kyo"; case 0x304E: return L"gyo";
            case 0x3057: return L"sho"; case 0x3058: return L"jo";
            case 0x3061: return L"cho"; case 0x3062: return L"jo";
            case 0x306B: return L"nyo"; case 0x3072: return L"hyo";
            case 0x3073: return L"byo"; case 0x3074: return L"pyo";
            case 0x307F: return L"myo"; case 0x308A: return L"ryo";
            case 0x3075: return L"fyo";
        }
    } else if (a == 0x3075) { // ふ + small vowel
        if (b == 0x3041) return L"fa";
        if (b == 0x3043) return L"fi";
        if (b == 0x3047) return L"fe";
        if (b == 0x3049) return L"fo";
    } else if (a == 0x3057 && b == 0x3047) {
        return L"she";
    } else if (a == 0x3061 && b == 0x3047) {
        return L"che";
    } else if (a == 0x3058 && b == 0x3047) {
        return L"je";
    } else if (a == 0x3066 && b == 0x3043) {
        return L"ti";
    } else if (a == 0x3067 && b == 0x3043) {
        return L"di";
    }
    return nullptr;
}

bool MatchField(const SearchToken& tok,
                const std::wstring& norm,
                const std::wstring& alnum,
                const std::wstring& kana,
                const std::wstring& romaji,
                const std::wstring& readKana,
                const std::wstring& readRomaji)
{
    if (norm.find(tok.full) != std::wstring::npos) return true;
    if (!tok.alnum.empty()) {
        if (alnum.find(tok.alnum) != std::wstring::npos) return true;
        if (!romaji.empty() && romaji.find(tok.alnum) != std::wstring::npos) return true;
        if (!readRomaji.empty() && readRomaji.find(tok.alnum) != std::wstring::npos) return true;
    }
    if (!tok.kana.empty()) {
        if (!kana.empty() && kana.find(tok.kana) != std::wstring::npos) return true;
        if (!readKana.empty() && readKana.find(tok.kana) != std::wstring::npos) return true;
    }
    if (!tok.fromRomaji.empty()) {
        if (!kana.empty() && kana.find(tok.fromRomaji) != std::wstring::npos) return true;
        if (!readKana.empty() && readKana.find(tok.fromRomaji) != std::wstring::npos) return true;
    }
    return false;
}

bool IsPrefixField(const SearchToken& tok,
                   const std::wstring& norm,
                   const std::wstring& alnum,
                   const std::wstring& kana,
                   const std::wstring& romaji,
                   const std::wstring& readKana,
                   const std::wstring& readRomaji)
{
    if (norm.rfind(tok.full, 0) == 0) return true;
    if (!tok.alnum.empty()) {
        if (alnum.rfind(tok.alnum, 0) == 0) return true;
        if (!romaji.empty() && romaji.rfind(tok.alnum, 0) == 0) return true;
        if (!readRomaji.empty() && readRomaji.rfind(tok.alnum, 0) == 0) return true;
    }
    if (!tok.kana.empty()) {
        if (!kana.empty() && kana.rfind(tok.kana, 0) == 0) return true;
        if (!readKana.empty() && readKana.rfind(tok.kana, 0) == 0) return true;
    }
    if (!tok.fromRomaji.empty()) {
        if (!kana.empty() && kana.rfind(tok.fromRomaji, 0) == 0) return true;
        if (!readKana.empty() && readKana.rfind(tok.fromRomaji, 0) == 0) return true;
    }
    return false;
}

} // namespace

// 2. Normalization & Romaji/Kana Conversion
std::wstring NormalizeForSearchW(std::wstring_view in) {
    if (in.empty()) return {};
    bool allAscii = true;
    for (wchar_t c : in) {
        if ((unsigned short)c >= 0x80u) { allAscii = false; break; }
    }
    if (allAscii) {
        std::wstring out;
        out.reserve(in.size());
        for (wchar_t c : in) {
            if (c >= L'A' && c <= L'Z') out.push_back((wchar_t)(c + 32));
            else if (c == L'\t' || c == L'\r' || c == L'\n') out.push_back(L' ');
            else if (c == L'/') out.push_back(L'\\');
            else out.push_back(c);
        }
        return out;
    }
    std::wstring folded = FoldJapaneseDakutenNFC(in);
    std::wstring out;
    out.reserve(folded.size());
    for (wchar_t c : folded) {
        if (c == 0x3000) {
            out.push_back(L' ');
        } else if (c >= 0xFF01 && c <= 0xFF5E) {
            out.push_back((wchar_t)(c - 0xFEE0));
        } else if (c >= 0xFF66 && c <= 0xFF9D) {
            out.push_back(HalfwidthKatakanaToFullwidth(c));
        } else if (c == L'\t' || c == L'\r' || c == L'\n') {
            out.push_back(L' ');
        } else if (c == L'/') {
            out.push_back(L'\\');
        } else {
            out.push_back(c);
        }
    }
    if (!out.empty()) {
        CharLowerBuffW(out.data(), (DWORD)out.size());
    }
    return out;
}

std::wstring StripNonAlnumForSearchW(std::wstring_view norm) {
    if (norm.empty()) return {};
    bool allAscii = true;
    for (wchar_t c : norm) {
        if ((unsigned short)c >= 0x80u) { allAscii = false; break; }
    }
    if (allAscii) {
        std::wstring out;
        out.reserve(norm.size());
        for (wchar_t c : norm) {
            if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) {
                out.push_back(c);
            }
        }
        return out;
    }
    std::vector<WORD> types(norm.size(), 0);
    if (!GetStringTypeW(CT_CTYPE1, norm.data(), (int)norm.size(), types.data())) {
        return std::wstring(norm);
    }
    std::wstring out;
    out.reserve(norm.size());
    for (size_t i = 0; i < norm.size(); i++) {
        if ((types[i] & (C1_ALPHA | C1_DIGIT)) != 0 || norm[i] == 0x30FC) {
            out.push_back(norm[i]);
        }
    }
    return out;
}

std::wstring KatakanaToHiraganaW(std::wstring_view in) {
    std::wstring out;
    out.reserve(in.size());
    for (wchar_t c : in) {
        if (c >= 0x30A1 && c <= 0x30F6) out.push_back((wchar_t)(c - 0x60));
        else out.push_back(c);
    }
    return out;
}

std::wstring HiraganaToRomajiW(std::wstring_view in) {
    std::wstring hira = KatakanaToHiraganaW(in);
    std::wstring out;
    out.reserve(hira.size() * 2);
    size_t i = 0;
    const size_t n = hira.size();
    while (i < n) {
        wchar_t c = hira[i];
        if (c == 0x3063 && i + 1 < n) { // small っ doubles next consonant
            const wchar_t* next = (i + 2 < n) ? DigraphHiraganaToRomaji(hira[i + 1], hira[i + 2]) : nullptr;
            if (!next) next = SingleHiraganaToRomaji(hira[i + 1]);
            if (next && next[0] != 0 && !IsAsciiVowel(next[0])) {
                out.push_back(next[0]);
            }
            i++;
            continue;
        }
        if (c == 0x30FC) { // ー repeats trailing vowel
            if (!out.empty() && IsAsciiVowel(out.back())) out.push_back(out.back());
            i++;
            continue;
        }
        if (i + 1 < n) {
            if (const wchar_t* d = DigraphHiraganaToRomaji(c, hira[i + 1])) {
                out += d;
                i += 2;
                continue;
            }
        }
        if (const wchar_t* s = SingleHiraganaToRomaji(c)) {
            out += s;
        } else {
            out.push_back(c);
        }
        i++;
    }
    return out;
}

std::wstring RomajiToHiraganaW(std::wstring_view in) {
    struct FastKanaEntry {
        const wchar_t* romaji;
        const wchar_t* hira;
        uint8_t rlen;
    };
    struct RomajiBuckets {
        std::vector<FastKanaEntry> byFirst[26];
        RomajiBuckets() {
            for (const auto& pair : kRomajiTable) {
                wchar_t f = pair.romaji[0];
                if (f >= L'a' && f <= L'z') {
                    byFirst[f - L'a'].push_back({ pair.romaji, pair.hira, (uint8_t)wcslen(pair.romaji) });
                }
            }
        }
    };
    static const RomajiBuckets s_buckets;

    std::wstring out;
    out.reserve(in.size());
    size_t i = 0;
    const size_t n = in.size();
    while (i < n) {
        wchar_t c = in[i];
        if (c < L'a' || c > L'z') {
            out.push_back(c);
            i++;
            continue;
        }
        // Doubled consonant (excluding nn/vowels/y/w) -> small っ
        if (i + 1 < n && c == in[i + 1] && IsAsciiConsonantForSokuon(c)) {
            out.push_back(0x3063);
            i++;
            continue;
        }
        bool matched = false;
        const auto& bucket = s_buckets.byFirst[c - L'a'];
        for (const auto& e : bucket) {
            if (i + e.rlen <= n) {
                bool eq = true;
                for (uint8_t k = 1; k < e.rlen; k++) {
                    if (in[i + k] != e.romaji[k]) { eq = false; break; }
                }
                if (eq) {
                    out += e.hira;
                    i += e.rlen;
                    matched = true;
                    break;
                }
            }
        }
        if (matched) continue;
        // Standalone 'n' before non-vowel/non-y or end-of-string -> ん
        if (c == L'n' && (i + 1 == n || (!IsAsciiVowel(in[i + 1]) && in[i + 1] != L'y'))) {
            out.push_back(0x3093);
            i++;
            continue;
        }
        out.push_back(c);
        i++;
    }
    return out;
}

bool ContainsKanjiW(std::wstring_view s) {
    for (wchar_t c : s) {
        if ((c >= 0x4E00 && c <= 0x9FFF) ||
            (c >= 0x3400 && c <= 0x4DBF) ||
            (c >= 0xF900 && c <= 0xFAFF) ||
            c == 0x3005) { // 々
            return true;
        }
    }
    return false;
}

// 3. Entry & Query Construction
int DirSearchTable::Intern(std::wstring_view rawRelDir) {
    if (rawRelDir.empty()) return -1;
    std::wstring key(rawRelDir);
    auto it = indexByRaw.find(key);
    if (it != indexByRaw.end()) return it->second;

    DirSearchEntry d;
    d.raw = key;
    d.norm = NormalizeForSearchW(rawRelDir);
    std::wstring alnum = StripNonAlnumForSearchW(d.norm);
    if (alnum == d.norm) {
        d.flags |= kSearchFlagAlnumSameAsNorm;
    } else {
        d.alnum = std::move(alnum);
    }
    const std::wstring& alnumRef = (d.flags & kSearchFlagAlnumSameAsNorm) ? d.norm : d.alnum;
    std::wstring kana = KatakanaToHiraganaW(alnumRef);
    if (HasHiraganaOrKatakanaW(kana)) {
        d.romaji = HiraganaToRomajiW(kana);
    } else if (HasAsciiAlphaW(alnumRef)) {
        kana = RomajiToHiraganaW(alnumRef);
    }
    if (kana == alnumRef) {
        d.flags |= kSearchFlagKanaSameAsAlnum;
    } else {
        d.kana = std::move(kana);
    }
    d.dirSegs = SplitPathSegmentsW(d.norm);

    int idx = (int)dirs.size();
    dirs.push_back(std::move(d));
    indexByRaw.emplace(std::move(key), idx);
    return idx;
}

void DirSearchTable::SetReading(int dirIdx, std::wstring_view kanaReading) {
    if (dirIdx < 0 || (size_t)dirIdx >= dirs.size() || kanaReading.empty()) return;
    std::wstring rn = StripNonAlnumForSearchW(NormalizeForSearchW(kanaReading));
    dirs[dirIdx].readingKana = KatakanaToHiraganaW(rn);
    dirs[dirIdx].readingRomaji = HiraganaToRomajiW(dirs[dirIdx].readingKana);
}

void DirSearchTable::Clear() {
    dirs.clear();
    indexByRaw.clear();
}

CompactSearchEntry MakeCompactSearchEntry(int index, int dirIdx, std::wstring_view name) {
    CompactSearchEntry e;
    e.index = index;
    e.dirIdx = dirIdx;
    e.nameNorm = NormalizeForSearchW(name);
    std::wstring alnum = StripNonAlnumForSearchW(e.nameNorm);
    if (alnum == e.nameNorm) {
        e.flags |= kSearchFlagAlnumSameAsNorm;
    } else {
        e.nameAlnum = std::move(alnum);
    }
    const std::wstring& alnumRef = (e.flags & kSearchFlagAlnumSameAsNorm) ? e.nameNorm : e.nameAlnum;
    std::wstring kana = KatakanaToHiraganaW(alnumRef);
    if (HasHiraganaOrKatakanaW(kana)) {
        e.nameRomaji = HiraganaToRomajiW(kana);
    } else if (HasAsciiAlphaW(alnumRef)) {
        kana = RomajiToHiraganaW(alnumRef);
    }
    if (kana == alnumRef) {
        e.flags |= kSearchFlagKanaSameAsAlnum;
    } else {
        e.nameKana = std::move(kana);
    }
    return e;
}

void SetCompactSearchEntryReading(CompactSearchEntry& entry, std::wstring_view nameKanaReading) {
    if (nameKanaReading.empty()) return;
    std::wstring rn = StripNonAlnumForSearchW(NormalizeForSearchW(nameKanaReading));
    entry.nameReadKana = KatakanaToHiraganaW(rn);
    entry.nameReadRomaji = HiraganaToRomajiW(entry.nameReadKana);
}

SearchEntry MakeSearchEntry(int index, std::wstring_view name, std::wstring_view relDir) {
    SearchEntry e;
    e.index = index;
    e.nameNorm = NormalizeForSearchW(name);
    e.nameAlnum = StripNonAlnumForSearchW(e.nameNorm);
    e.nameKana = KatakanaToHiraganaW(e.nameAlnum);
    if (HasHiraganaOrKatakanaW(e.nameKana)) {
        e.nameRomaji = HiraganaToRomajiW(e.nameKana);
    } else if (HasAsciiAlphaW(e.nameAlnum)) {
        // Allows Hiragana queries to match Romaji filenames too (e.g. ひみつ -> himitsu.zip).
        e.nameKana = RomajiToHiraganaW(e.nameAlnum);
    }
    if (!relDir.empty()) {
        e.relDirNorm = NormalizeForSearchW(relDir);
        e.relDirAlnum = StripNonAlnumForSearchW(e.relDirNorm);
        e.relDirKana = KatakanaToHiraganaW(e.relDirAlnum);
        if (HasHiraganaOrKatakanaW(e.relDirKana)) {
            e.relDirRomaji = HiraganaToRomajiW(e.relDirKana);
        } else if (HasAsciiAlphaW(e.relDirAlnum)) {
            e.relDirKana = RomajiToHiraganaW(e.relDirAlnum);
        }
    }
    return e;
}

void SetSearchEntryReadings(SearchEntry& entry, std::wstring_view nameKanaReading, std::wstring_view relDirKanaReading) {
    if (!nameKanaReading.empty()) {
        std::wstring rn = StripNonAlnumForSearchW(NormalizeForSearchW(nameKanaReading));
        entry.nameReadingKana = KatakanaToHiraganaW(rn);
        entry.nameReadingRomaji = HiraganaToRomajiW(entry.nameReadingKana);
    }
    if (!relDirKanaReading.empty()) {
        std::wstring rn = StripNonAlnumForSearchW(NormalizeForSearchW(relDirKanaReading));
        entry.relDirReadingKana = KatakanaToHiraganaW(rn);
        entry.relDirReadingRomaji = HiraganaToRomajiW(entry.relDirReadingKana);
    }
}

SearchQuery ParseThumbSearchQuery(std::wstring_view query) {
    SearchQuery q;
    std::wstring norm = NormalizeForSearchW(query);
    size_t i = 0;
    const size_t n = norm.size();
    while (i < n) {
        while (i < n && norm[i] == L' ') i++;
        if (i >= n) break;
        size_t j = i;
        while (j < n && norm[j] != L' ') j++;
        SearchToken tok;
        tok.full = norm.substr(i, j - i);
        tok.alnum = StripNonAlnumForSearchW(tok.full);
        if (!tok.alnum.empty()) {
            tok.kana = KatakanaToHiraganaW(tok.alnum);
            if (HasAsciiAlphaW(tok.alnum)) {
                tok.fromRomaji = RomajiToHiraganaW(tok.alnum);
            }
        }
        if (!tok.full.empty()) {
            q.tokens.push_back(std::move(tok));
        }
        i = j;
    }
    return q;
}

// 4. Matching & Ranking
bool MatchThumbSearchEntry(const SearchQuery& q, const SearchEntry& entry, int& outScore) {
    outScore = 2;
    if (q.tokens.empty()) {
        outScore = 0;
        return true;
    }

    bool allInName = true;
    for (const auto& tok : q.tokens) {
        if (MatchField(tok, entry.nameNorm, entry.nameAlnum, entry.nameKana,
                       entry.nameRomaji, entry.nameReadingKana, entry.nameReadingRomaji)) {
            continue;
        }
        allInName = false;
        if (!entry.relDirNorm.empty() &&
            MatchField(tok, entry.relDirNorm, entry.relDirAlnum, entry.relDirKana,
                       entry.relDirRomaji, entry.relDirReadingKana, entry.relDirReadingRomaji)) {
            continue;
        }
        // Cross-boundary match spanning relDir + "\\" + name.
        if (!entry.relDirNorm.empty()) {
            std::wstring combNorm = entry.relDirNorm + L"\\" + entry.nameNorm;
            std::wstring combAlnum = entry.relDirAlnum + entry.nameAlnum;
            if (combNorm.find(tok.full) != std::wstring::npos ||
                (!tok.alnum.empty() && combAlnum.find(tok.alnum) != std::wstring::npos)) {
                continue;
            }
        }
        return false;
    }

    if (allInName) {
        bool isPrefix = IsPrefixField(q.tokens[0], entry.nameNorm, entry.nameAlnum, entry.nameKana,
                                      entry.nameRomaji, entry.nameReadingKana, entry.nameReadingRomaji);
        outScore = isPrefix ? 0 : 1;
    } else {
        outScore = 2;
    }
    return true;
}

std::vector<int> FilterThumbSearchEntries(
    const SearchQuery& q,
    const std::vector<SearchEntry>& entries,
    const std::vector<ArchiveSortKey>* sortKeys)
{
    struct MatchRec {
        int pos = 0;
        int score = 0;
    };
    std::vector<MatchRec> matches;
    matches.reserve(entries.size());

    if (q.Empty()) {
        std::vector<int> all;
        all.reserve(entries.size());
        for (const auto& e : entries) all.push_back(e.index);
        return all;
    }

    for (size_t i = 0; i < entries.size(); i++) {
        int score = 0;
        if (MatchThumbSearchEntry(q, entries[i], score)) {
            matches.push_back({ (int)i, score });
        }
    }

    std::sort(matches.begin(), matches.end(), [&](const MatchRec& a, const MatchRec& b) {
        if (a.score != b.score) return a.score < b.score;
        if (sortKeys && (size_t)a.pos < sortKeys->size() && (size_t)b.pos < sortKeys->size()) {
            const auto& ka = (*sortKeys)[a.pos];
            const auto& kb = (*sortKeys)[b.pos];
            if (ka.dirSegs != kb.dirSegs || ka.fileName != kb.fileName) {
                return LessArchiveSortKey(ka, kb);
            }
        }
        return entries[a.pos].index < entries[b.pos].index;
    });

    std::vector<int> out;
    out.reserve(matches.size());
    for (const auto& m : matches) out.push_back(entries[m.pos].index);
    return out;
}

std::vector<int> FilterThumbSearchEntriesDual(
    const SearchQuery& q,
    const std::vector<SearchEntry>& baseEntries,
    const std::vector<ArchiveSortKey>& baseSortKeys,
    const std::vector<SearchEntry>* subEntries,
    const std::vector<ArchiveSortKey>* subSortKeys,
    size_t maxNaturalSort)
{
    if (q.Empty()) {
        std::vector<int> all;
        all.reserve(baseEntries.size());
        for (const auto& e : baseEntries) all.push_back(e.index);
        return all;
    }

    struct MatchRec {
        bool isSub = false;
        int pos = 0;
        int score = 0;
    };
    std::vector<MatchRec> matches;
    matches.reserve(256);

    for (size_t i = 0; i < baseEntries.size(); i++) {
        int score = 0;
        if (MatchThumbSearchEntry(q, baseEntries[i], score)) {
            matches.push_back({ false, (int)i, score });
        }
    }
    if (subEntries) {
        for (size_t i = 0; i < subEntries->size(); i++) {
            int score = 0;
            if (MatchThumbSearchEntry(q, (*subEntries)[i], score)) {
                matches.push_back({ true, (int)i, score });
            }
        }
    }

    auto cmp = [&](const MatchRec& a, const MatchRec& b) {
        if (a.score != b.score) return a.score < b.score;
        const auto* sa = a.isSub ? subSortKeys : &baseSortKeys;
        const auto* sb = b.isSub ? subSortKeys : &baseSortKeys;
        if (sa && sb && (size_t)a.pos < sa->size() && (size_t)b.pos < sb->size()) {
            const auto& ka = (*sa)[a.pos];
            const auto& kb = (*sb)[b.pos];
            if (ka.dirSegs != kb.dirSegs || ka.fileName != kb.fileName) {
                return LessArchiveSortKey(ka, kb);
            }
        }
        if (a.isSub != b.isSub) return !a.isSub;
        return a.pos < b.pos;
    };

    if (matches.size() <= maxNaturalSort) {
        std::sort(matches.begin(), matches.end(), cmp);
    } else {
        // Keep 1-char queries instant: sort top maxNaturalSort by relevance, keep remainder by score only.
        std::partial_sort(matches.begin(), matches.begin() + (ptrdiff_t)maxNaturalSort, matches.end(), cmp);
    }

    std::vector<int> out;
    out.reserve(matches.size());
    for (const auto& m : matches) {
        out.push_back(m.isSub ? (*subEntries)[m.pos].index : baseEntries[m.pos].index);
    }
    return out;
}

bool MatchCompactSearchEntry(const SearchQuery& q, const CompactSearchEntry& entry, const DirSearchTable* dirTable, int& outScore) {
    outScore = 2;
    if (q.tokens.empty()) {
        outScore = 0;
        return true;
    }
    const std::wstring& nNorm = entry.nameNorm;
    const std::wstring& nAlnum = (entry.flags & kSearchFlagAlnumSameAsNorm) ? nNorm : entry.nameAlnum;
    const std::wstring& nKana = (entry.flags & kSearchFlagKanaSameAsAlnum) ? nAlnum : entry.nameKana;
    const DirSearchEntry* dir = (dirTable && entry.dirIdx >= 0 && (size_t)entry.dirIdx < dirTable->dirs.size())
        ? &dirTable->dirs[entry.dirIdx]
        : nullptr;

    bool allInName = true;
    for (const auto& tok : q.tokens) {
        if (MatchField(tok, nNorm, nAlnum, nKana, entry.nameRomaji, entry.nameReadKana, entry.nameReadRomaji)) {
            continue;
        }
        allInName = false;
        if (dir) {
            const std::wstring& dNorm = dir->norm;
            const std::wstring& dAlnum = (dir->flags & kSearchFlagAlnumSameAsNorm) ? dNorm : dir->alnum;
            const std::wstring& dKana = (dir->flags & kSearchFlagKanaSameAsAlnum) ? dAlnum : dir->kana;
            if (MatchField(tok, dNorm, dAlnum, dKana, dir->romaji, dir->readingKana, dir->readingRomaji)) {
                continue;
            }
            std::wstring combNorm = dNorm + L"\\" + nNorm;
            std::wstring combAlnum = dAlnum + nAlnum;
            if (combNorm.find(tok.full) != std::wstring::npos ||
                (!tok.alnum.empty() && combAlnum.find(tok.alnum) != std::wstring::npos)) {
                continue;
            }
        }
        return false;
    }

    if (allInName) {
        bool isPrefix = IsPrefixField(q.tokens[0], nNorm, nAlnum, nKana,
                                      entry.nameRomaji, entry.nameReadKana, entry.nameReadRomaji);
        outScore = isPrefix ? 0 : 1;
    } else {
        outScore = 2;
    }
    return true;
}

std::vector<int> FilterCompactSearchEntriesDual(
    const SearchQuery& q,
    const std::vector<CompactSearchEntry>& baseEntries,
    const DirSearchTable* baseDirTable,
    const std::vector<CompactSearchEntry>* subEntries,
    const DirSearchTable* subDirTable,
    size_t maxNaturalSort)
{
    if (q.Empty()) {
        std::vector<int> all;
        all.reserve(baseEntries.size());
        for (const auto& e : baseEntries) all.push_back(e.index);
        return all;
    }

    struct MatchRec {
        bool isSub = false;
        int pos = 0;
        int score = 0;
    };
    std::vector<MatchRec> matches;
    matches.reserve(256);

    for (size_t i = 0; i < baseEntries.size(); i++) {
        if (baseEntries[i].index == -1) continue;
        int score = 0;
        if (MatchCompactSearchEntry(q, baseEntries[i], baseDirTable, score)) {
            matches.push_back({ false, (int)i, score });
        }
    }
    if (subEntries) {
        for (size_t i = 0; i < subEntries->size(); i++) {
            if ((*subEntries)[i].index == -1) continue;
            int score = 0;
            if (MatchCompactSearchEntry(q, (*subEntries)[i], subDirTable, score)) {
                matches.push_back({ true, (int)i, score });
            }
        }
    }

    auto cmp = [&](const MatchRec& a, const MatchRec& b) {
        if (a.score != b.score) return a.score < b.score;
        const auto& ea = a.isSub ? (*subEntries)[a.pos] : baseEntries[a.pos];
        const auto& eb = b.isSub ? (*subEntries)[b.pos] : baseEntries[b.pos];
        const auto* ta = a.isSub ? subDirTable : baseDirTable;
        const auto* tb = b.isSub ? subDirTable : baseDirTable;
        bool sameDir = (ta == tb && ea.dirIdx == eb.dirIdx);
        if (!sameDir) {
            static const std::vector<std::wstring> kEmptySegs;
            const auto& sa = (ta && ea.dirIdx >= 0 && (size_t)ea.dirIdx < ta->dirs.size())
                ? ta->dirs[ea.dirIdx].dirSegs : kEmptySegs;
            const auto& sb = (tb && eb.dirIdx >= 0 && (size_t)eb.dirIdx < tb->dirs.size())
                ? tb->dirs[eb.dirIdx].dirSegs : kEmptySegs;
            int cd = ComparePathSegmentsNaturalW(sa, sb);
            if (cd != 0) return cd < 0;
        }
        int cf = StrCmpLogicalW(ea.nameNorm.c_str(), eb.nameNorm.c_str());
        if (cf != 0) return cf < 0;
        if (a.isSub != b.isSub) return !a.isSub;
        return a.pos < b.pos;
    };

    if (matches.size() <= maxNaturalSort) {
        std::sort(matches.begin(), matches.end(), cmp);
    } else {
        std::partial_sort(matches.begin(), matches.begin() + (ptrdiff_t)maxNaturalSort, matches.end(), cmp);
    }

    std::vector<int> out;
    out.reserve(matches.size());
    for (const auto& m : matches) {
        out.push_back(m.isSub ? (*subEntries)[m.pos].index : baseEntries[m.pos].index);
    }
    return out;
}

// 5. Opportunistic Windows MS-IME (IFELanguage) Kanji -> Hiragana Background Worker
struct JpImeReadingWorker::Impl {
    ImeReadingsReadyFn onReady;
    std::atomic<bool> probed{ false };
    std::atomic<bool> available{ false };
    std::atomic<bool> stopping{ false };
    std::atomic<uint64_t> activeGen{ 0 };
    std::mutex mtx;
    std::condition_variable cv;
    struct Task {
        uint64_t gen = 0;
        ImeReadingReq req;
    };
    std::vector<Task> queue;
    std::unordered_map<std::wstring, std::wstring> readingCache;
    std::thread worker;

    void Run() {
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFE_Lang* fe = SUCCEEDED(hrCom) ? CreateAndOpenJpIme() : nullptr;
        available.store(fe != nullptr, std::memory_order_release);
        probed.store(true, std::memory_order_release);
        LogFmt(LogLevel::Info, "JP IME (IFELanguage) detected: %d", fe ? 1 : 0);
        if (!fe) {
            if (SUCCEEDED(hrCom)) CoUninitialize();
            return;
        }

        std::vector<ImeReadingResult> batch;
        batch.reserve(32);
        uint64_t batchGen = 0;

        while (true) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(mtx);
                if (!batch.empty() && queue.empty()) {
                    auto out = std::move(batch);
                    batch.clear();
                    uint64_t g = batchGen;
                    lock.unlock();
                    if (onReady && g == activeGen.load(std::memory_order_acquire)) {
                        onReady(g, std::move(out));
                    }
                    lock.lock();
                }
                cv.wait(lock, [&]() { return stopping.load() || !queue.empty(); });
                if (stopping.load()) break;
                task = std::move(queue.back());
                queue.pop_back();
            }

            if (task.gen != activeGen.load(std::memory_order_acquire)) continue;

            auto resolveOne = [&](const std::wstring& s, bool& outIsNew) -> std::wstring {
                outIsNew = false;
                if (s.empty() || !ContainsKanjiW(s)) return {};
                {
                    std::lock_guard<std::mutex> lock(mtx);
                    auto it = readingCache.find(s);
                    if (it != readingCache.end()) return it->second;
                }
                std::wstring kana;
                if (CallGetPhonetic(fe, s, kana)) {
                    {
                        std::lock_guard<std::mutex> lock(mtx);
                        auto ins = readingCache.emplace(s, kana);
                        if (!ins.second && ins.first->second.empty()) ins.first->second = kana;
                    }
                    outIsNew = true;
                    return kana;
                }
                {
                    std::lock_guard<std::mutex> lock(mtx);
                    readingCache.emplace(s, std::wstring{});
                }
                return {};
            };

            ImeReadingResult r;
            r.code = task.req.code;
            r.isDir = task.req.isDir;
            if (task.req.isDir) {
                r.relDirReading = resolveOne(task.req.relDir, r.relDirIsNew);
                if (r.relDirIsNew) r.relDirOrig = task.req.relDir;
            } else {
                r.nameReading = resolveOne(task.req.name, r.nameIsNew);
                if (r.nameIsNew) r.nameOrig = task.req.name;
                if (!task.req.relDir.empty()) {
                    r.relDirReading = resolveOne(task.req.relDir, r.relDirIsNew);
                    if (r.relDirIsNew) r.relDirOrig = task.req.relDir;
                }
            }
            if (!r.nameReading.empty() || !r.relDirReading.empty()) {
                if (!batch.empty() && batchGen != task.gen) {
                    batch.clear();
                }
                batchGen = task.gen;
                batch.push_back(std::move(r));
                if (batch.size() >= 32 && onReady && batchGen == activeGen.load(std::memory_order_acquire)) {
                    onReady(batchGen, std::move(batch));
                    batch.clear();
                    batch.reserve(32);
                }
            }
        }

        fe->Close();
        fe->Release();
        if (SUCCEEDED(hrCom)) CoUninitialize();
    }
};

JpImeReadingWorker::JpImeReadingWorker() : impl_(std::make_unique<Impl>()) {}
JpImeReadingWorker::~JpImeReadingWorker() { Stop(); }

void JpImeReadingWorker::Start(ImeReadingsReadyFn onReady) {
    Stop();
    impl_->onReady = std::move(onReady);
    impl_->stopping = false;
    impl_->worker = std::thread([this]() { impl_->Run(); });
}

void JpImeReadingWorker::Stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        impl_->stopping = true;
        impl_->activeGen.fetch_add(1, std::memory_order_acq_rel);
        impl_->queue.clear();
    }
    impl_->cv.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
}

bool JpImeReadingWorker::IsAvailable() const {
    return impl_->available.load(std::memory_order_acquire);
}

bool JpImeReadingWorker::IsProbed() const {
    return impl_->probed.load(std::memory_order_acquire);
}

void JpImeReadingWorker::SeedCache(const std::vector<std::pair<std::wstring, std::wstring>>& pairs) {
    if (pairs.empty()) return;
    std::lock_guard<std::mutex> lock(impl_->mtx);
    for (const auto& kv : pairs) {
        if (!kv.first.empty() && !kv.second.empty()) {
            impl_->readingCache[kv.first] = kv.second;
        }
    }
}

void JpImeReadingWorker::SetGeneration(uint64_t gen) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->activeGen.store(gen, std::memory_order_release);
    impl_->queue.clear();
}

void JpImeReadingWorker::Enqueue(uint64_t gen, std::vector<ImeReadingReq>&& reqs) {
    if (reqs.empty()) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        if (gen != impl_->activeGen.load(std::memory_order_acquire)) return;
        for (auto it = reqs.rbegin(); it != reqs.rend(); ++it) {
            if (it->isDir) {
                if (!ContainsKanjiW(it->relDir)) continue;
            } else {
                if (!ContainsKanjiW(it->name) && !ContainsKanjiW(it->relDir)) continue;
            }
            impl_->queue.push_back({ gen, std::move(*it) });
        }
    }
    impl_->cv.notify_all();
}

bool ProbeJpImeAndConvertKanji(const std::wstring& input, std::wstring& outHiragana) {
    outHiragana.clear();
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool didInit = SUCCEEDED(hrCom);
    IFE_Lang* fe = CreateAndOpenJpIme();
    if (!fe) {
        if (didInit) CoUninitialize();
        return false;
    }
    bool ok = CallGetPhonetic(fe, input, outHiragana);
    fe->Close();
    fe->Release();
    if (didInit) CoUninitialize();
    return ok;
}

} // namespace mm
