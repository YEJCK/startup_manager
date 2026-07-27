/*
 * sm_ai.c — 接入 Claude Messages API，判断哪些启动项可以安全关闭
 *
 * 没有第三方依赖，所以这里自带三样东西：
 *   1. DPAPI 加密的配置存储（API 密钥不以明文落盘）
 *   2. 极简 JSON 读写（够用即可，不追求通用）
 *   3. WinHTTP 客户端
 *
 * 隐私：启动项的命令行里含用户名和已装软件清单。这个功能默认关闭，
 * 必须由用户显式配置密钥并同意发送内容之后才会联网；发送前还会把
 * 用户目录替换成 %USERPROFILE%。
 */

#include "sm.h"
#include <winhttp.h>
#include <dpapi.h>

AiConfig g_ai;

#define AI_REG_PATH   L"SOFTWARE\\StartupManager\\AI"
#define AI_VERSION    L"2023-06-01"     /* Anthropic 的 anthropic-version */
#define AI_BATCH      20      /* 每次请求分析多少条，控制单次提示词长度 */

/* ── 服务商预设 ───────────────────────────────────────────────── */

static const AiPreset g_presets[] = {
    { L"DeepSeek",          AI_PROV_OPENAI,    L"api.deepseek.com",
      L"/v1/chat/completions", 443, TRUE, L"deepseek-chat",
      L"platform.deepseek.com → API keys" },

    { L"通义千问（阿里云百炼）", AI_PROV_OPENAI, L"dashscope.aliyuncs.com",
      L"/compatible-mode/v1/chat/completions", 443, TRUE, L"qwen-plus",
      L"bailian.console.aliyun.com → API-KEY" },

    { L"Kimi（月之暗面）",   AI_PROV_OPENAI,    L"api.moonshot.cn",
      L"/v1/chat/completions", 443, TRUE, L"moonshot-v1-8k",
      L"platform.moonshot.cn → API Key" },

    { L"智谱 GLM",          AI_PROV_OPENAI,    L"open.bigmodel.cn",
      L"/api/paas/v4/chat/completions", 443, TRUE, L"glm-4-plus",
      L"bigmodel.cn → 接口密钥" },

    { L"硅基流动",           AI_PROV_OPENAI,    L"api.siliconflow.cn",
      L"/v1/chat/completions", 443, TRUE, L"Qwen/Qwen2.5-7B-Instruct",
      L"cloud.siliconflow.cn → API 密钥" },

    { L"OpenAI",            AI_PROV_OPENAI,    L"api.openai.com",
      L"/v1/chat/completions", 443, TRUE, L"gpt-4o",
      L"platform.openai.com → API keys" },

    { L"Claude（Anthropic）", AI_PROV_ANTHROPIC, L"api.anthropic.com",
      L"/v1/messages", 443, TRUE, L"claude-opus-5",
      L"console.anthropic.com → API Keys" },

    { L"Ollama（本机）",     AI_PROV_OPENAI,    L"127.0.0.1",
      L"/v1/chat/completions", 11434, FALSE, L"qwen2.5",
      L"本机运行，无需密钥" },

    { L"自定义",             AI_PROV_OPENAI,    L"",
      L"/v1/chat/completions", 443, TRUE, L"",
      L"手动填写地址与模型名" },
};

const AiPreset* sm_ai_presets(int* count)
{
    if (count) *count = (int)(sizeof(g_presets) / sizeof(g_presets[0]));
    return g_presets;
}

/* ── 动态字节缓冲 ─────────────────────────────────────────────── */

typedef struct {
    char*  data;
    size_t len, cap;
} Buf;

static void buf_init(Buf* b) { b->data = NULL; b->len = 0; b->cap = 0; }
static void buf_free(Buf* b) { free(b->data); buf_init(b); }

static BOOL buf_append(Buf* b, const char* s, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n + 1) cap *= 2;
        char* p = (char*)realloc(b->data, cap);
        if (!p) return FALSE;
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return TRUE;
}

static BOOL buf_puts(Buf* b, const char* s) { return buf_append(b, s, strlen(s)); }

/* 宽字符 → UTF-8，并按 JSON 规则转义后写入缓冲区 */
static BOOL buf_put_json_string(Buf* b, const WCHAR* s)
{
    if (!buf_puts(b, "\"")) return FALSE;
    if (s) {
        int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
        if (n > 1) {
            char* u8 = (char*)malloc((size_t)n);
            if (!u8) return FALSE;
            WideCharToMultiByte(CP_UTF8, 0, s, -1, u8, n, NULL, NULL);

            for (const unsigned char* p = (unsigned char*)u8; *p; p++) {
                char esc[8];
                switch (*p) {
                case '"':  buf_puts(b, "\\\""); break;
                case '\\': buf_puts(b, "\\\\"); break;
                case '\n': buf_puts(b, "\\n");  break;
                case '\r': buf_puts(b, "\\r");  break;
                case '\t': buf_puts(b, "\\t");  break;
                default:
                    if (*p < 0x20) {
                        /* 其余控制字符走 \u00XX；UTF-8 高位字节原样输出 */
                        _snprintf(esc, sizeof(esc), "\\u%04x", *p);
                        buf_puts(b, esc);
                    } else {
                        char c = (char)*p;
                        buf_append(b, &c, 1);
                    }
                }
            }
            free(u8);
        }
    }
    return buf_puts(b, "\"");
}

/* ── 极简 JSON 解析 ───────────────────────────────────────────── */

typedef enum { JV_NULL, JV_BOOL, JV_NUM, JV_STR, JV_ARR, JV_OBJ } JvType;

typedef struct JsonVal {
    JvType type;
    double num;
    BOOL   bval;
    WCHAR* str;                 /* JV_STR */
    WCHAR** keys;               /* JV_OBJ */
    struct JsonVal** kids;      /* JV_ARR / JV_OBJ */
    int count, cap;
} JsonVal;

static void json_free(JsonVal* v)
{
    if (!v) return;
    free(v->str);
    for (int i = 0; i < v->count; i++) {
        if (v->keys) free(v->keys[i]);
        json_free(v->kids[i]);
    }
    free(v->keys);
    free(v->kids);
    free(v);
}

static BOOL json_push(JsonVal* v, WCHAR* key, JsonVal* kid)
{
    if (v->count == v->cap) {
        int cap = v->cap ? v->cap * 2 : 8;
        JsonVal** k = (JsonVal**)realloc(v->kids, (size_t)cap * sizeof(*k));
        if (!k) return FALSE;
        v->kids = k;
        if (v->type == JV_OBJ) {
            WCHAR** ks = (WCHAR**)realloc(v->keys, (size_t)cap * sizeof(*ks));
            if (!ks) return FALSE;
            v->keys = ks;
        }
        v->cap = cap;
    }
    if (v->type == JV_OBJ) v->keys[v->count] = key;
    v->kids[v->count] = kid;
    v->count++;
    return TRUE;
}

static void skip_ws(const WCHAR** p)
{
    while (**p == L' ' || **p == L'\t' || **p == L'\n' || **p == L'\r') (*p)++;
}

static WCHAR* parse_string(const WCHAR** p)
{
    if (**p != L'"') return NULL;
    (*p)++;

    size_t cap = 32, len = 0;
    WCHAR* out = (WCHAR*)malloc(cap * sizeof(WCHAR));
    if (!out) return NULL;

    while (**p && **p != L'"') {
        WCHAR c = **p;
        if (c == L'\\') {
            (*p)++;
            switch (**p) {
            case L'n': c = L'\n'; break;
            case L't': c = L'\t'; break;
            case L'r': c = L'\r'; break;
            case L'b': c = L'\b'; break;
            case L'f': c = L'\f'; break;
            case L'u': {
                WCHAR hex[5] = {0};
                for (int i = 0; i < 4 && (*p)[1 + i]; i++) hex[i] = (*p)[1 + i];
                c = (WCHAR)wcstoul(hex, NULL, 16);
                *p += 4;
                break;
            }
            default: c = **p;
            }
            if (!**p) break;
        }
        if (len + 2 > cap) {
            cap *= 2;
            WCHAR* q = (WCHAR*)realloc(out, cap * sizeof(WCHAR));
            if (!q) { free(out); return NULL; }
            out = q;
        }
        out[len++] = c;
        (*p)++;
    }
    if (**p == L'"') (*p)++;
    out[len] = L'\0';
    return out;
}

static JsonVal* json_parse_value(const WCHAR** p, int depth)
{
    if (depth > 64) return NULL;
    skip_ws(p);

    JsonVal* v = (JsonVal*)calloc(1, sizeof(JsonVal));
    if (!v) return NULL;

    if (**p == L'{') {
        v->type = JV_OBJ;
        (*p)++;
        skip_ws(p);
        if (**p == L'}') { (*p)++; return v; }
        for (;;) {
            skip_ws(p);
            WCHAR* key = parse_string(p);
            if (!key) { json_free(v); return NULL; }
            skip_ws(p);
            if (**p != L':') { free(key); json_free(v); return NULL; }
            (*p)++;
            JsonVal* kid = json_parse_value(p, depth + 1);
            if (!kid) { free(key); json_free(v); return NULL; }
            if (!json_push(v, key, kid)) { free(key); json_free(kid); json_free(v); return NULL; }
            skip_ws(p);
            if (**p == L',') { (*p)++; continue; }
            if (**p == L'}') { (*p)++; break; }
            json_free(v);
            return NULL;
        }
        return v;
    }

    if (**p == L'[') {
        v->type = JV_ARR;
        (*p)++;
        skip_ws(p);
        if (**p == L']') { (*p)++; return v; }
        for (;;) {
            JsonVal* kid = json_parse_value(p, depth + 1);
            if (!kid) { json_free(v); return NULL; }
            if (!json_push(v, NULL, kid)) { json_free(kid); json_free(v); return NULL; }
            skip_ws(p);
            if (**p == L',') { (*p)++; continue; }
            if (**p == L']') { (*p)++; break; }
            json_free(v);
            return NULL;
        }
        return v;
    }

    if (**p == L'"') {
        v->type = JV_STR;
        v->str = parse_string(p);
        if (!v->str) { json_free(v); return NULL; }
        return v;
    }

    if (wcsncmp(*p, L"true", 4) == 0)  { v->type = JV_BOOL; v->bval = TRUE;  *p += 4; return v; }
    if (wcsncmp(*p, L"false", 5) == 0) { v->type = JV_BOOL; v->bval = FALSE; *p += 5; return v; }
    if (wcsncmp(*p, L"null", 4) == 0)  { v->type = JV_NULL; *p += 4; return v; }

    {
        WCHAR* end = NULL;
        v->type = JV_NUM;
        v->num = wcstod(*p, &end);
        if (end == *p) { json_free(v); return NULL; }
        *p = end;
        return v;
    }
}

static JsonVal* json_parse(const WCHAR* text)
{
    const WCHAR* p = text;
    return json_parse_value(&p, 0);
}

static JsonVal* json_get(const JsonVal* v, const WCHAR* key)
{
    if (!v || v->type != JV_OBJ) return NULL;
    for (int i = 0; i < v->count; i++)
        if (v->keys[i] && wcscmp(v->keys[i], key) == 0) return v->kids[i];
    return NULL;
}

static JsonVal* json_at(const JsonVal* v, int i)
{
    if (!v || v->type != JV_ARR || i < 0 || i >= v->count) return NULL;
    return v->kids[i];
}

static const WCHAR* json_str(const JsonVal* v)
{
    return (v && v->type == JV_STR && v->str) ? v->str : NULL;
}

/* ── 配置：注册表 + DPAPI ─────────────────────────────────────── */

static BOOL reg_read_dword(HKEY key, const WCHAR* name, DWORD* out)
{
    DWORD size = sizeof(DWORD), type = 0;
    return RegQueryValueExW(key, name, NULL, &type, (BYTE*)out, &size) == ERROR_SUCCESS
           && type == REG_DWORD;
}

static void reg_read_str(HKEY key, const WCHAR* name, WCHAR* out, DWORD cch)
{
    DWORD bytes = cch * sizeof(WCHAR), type = 0;
    if (RegQueryValueExW(key, name, NULL, &type, (BYTE*)out, &bytes) != ERROR_SUCCESS
        || (type != REG_SZ && type != REG_EXPAND_SZ))
        out[0] = L'\0';
    else
        out[cch - 1] = L'\0';
}

void sm_ai_load_config(void)
{
    memset(&g_ai, 0, sizeof(g_ai));
    /* 默认落在第一个预设上（DeepSeek），国内直连可用 */
    g_ai.provider = g_presets[0].provider;
    sm_strcpy(g_ai.model, SM_AI_MODEL_LEN, g_presets[0].model);
    sm_strcpy(g_ai.host,  SM_AI_HOST_LEN,  g_presets[0].host);
    sm_strcpy(g_ai.path,  SM_AI_PATH_LEN,  g_presets[0].path);
    g_ai.port    = g_presets[0].port;
    g_ai.use_tls = g_presets[0].use_tls;
    g_ai.redact_paths = TRUE;

    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, AI_REG_PATH, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return;

    DWORD dw = 0;
    if (reg_read_dword(key, L"Consented", &dw))    g_ai.consented    = (dw != 0);
    if (reg_read_dword(key, L"RedactPaths", &dw))  g_ai.redact_paths = (dw != 0);
    if (reg_read_dword(key, L"Provider", &dw))
        g_ai.provider = (dw == AI_PROV_ANTHROPIC) ? AI_PROV_ANTHROPIC : AI_PROV_OPENAI;
    if (reg_read_dword(key, L"Port", &dw) && dw > 0 && dw < 65536)
        g_ai.port = (int)dw;
    if (reg_read_dword(key, L"UseTls", &dw))       g_ai.use_tls = (dw != 0);

    WCHAR tmp[SM_AI_MODEL_LEN];
    reg_read_str(key, L"Model", tmp, SM_AI_MODEL_LEN);
    if (tmp[0]) sm_strcpy(g_ai.model, SM_AI_MODEL_LEN, tmp);

    WCHAR host[SM_AI_HOST_LEN];
    reg_read_str(key, L"Host", host, SM_AI_HOST_LEN);
    if (host[0]) sm_strcpy(g_ai.host, SM_AI_HOST_LEN, host);

    WCHAR path[SM_AI_PATH_LEN];
    reg_read_str(key, L"Path", path, SM_AI_PATH_LEN);
    if (path[0]) sm_strcpy(g_ai.path, SM_AI_PATH_LEN, path);

    /* 密钥：DPAPI 密文 */
    DWORD blob_size = 0, type = 0;
    if (RegQueryValueExW(key, L"ApiKey", NULL, &type, NULL, &blob_size) == ERROR_SUCCESS
        && type == REG_BINARY && blob_size > 0 && blob_size < (1u << 20)) {
        BYTE* blob = (BYTE*)malloc(blob_size);
        if (blob && RegQueryValueExW(key, L"ApiKey", NULL, &type,
                                     blob, &blob_size) == ERROR_SUCCESS) {
            DATA_BLOB in = { blob_size, blob }, out = {0};
            if (CryptUnprotectData(&in, NULL, NULL, NULL, NULL, 0, &out)) {
                if (out.cbData < SM_AI_KEY_LEN * sizeof(WCHAR)) {
                    memcpy(g_ai.api_key, out.pbData, out.cbData);
                    g_ai.api_key[out.cbData / sizeof(WCHAR)] = L'\0';
                }
                SecureZeroMemory(out.pbData, out.cbData);
                LocalFree(out.pbData);
            }
        }
        free(blob);
    }
    g_ai.configured = (g_ai.host[0] && g_ai.path[0] && g_ai.model[0]);
    RegCloseKey(key);
}

BOOL sm_ai_save_config(void)
{
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, AI_REG_PATH, 0, NULL, 0,
                        KEY_SET_VALUE, NULL, &key, NULL) != ERROR_SUCCESS)
        return FALSE;

    DWORD dw;
    dw = g_ai.consented    ? 1 : 0; RegSetValueExW(key, L"Consented",   0, REG_DWORD, (BYTE*)&dw, sizeof(dw));
    dw = g_ai.redact_paths ? 1 : 0; RegSetValueExW(key, L"RedactPaths", 0, REG_DWORD, (BYTE*)&dw, sizeof(dw));
    dw = (DWORD)g_ai.provider;      RegSetValueExW(key, L"Provider",    0, REG_DWORD, (BYTE*)&dw, sizeof(dw));
    dw = (DWORD)g_ai.port;          RegSetValueExW(key, L"Port",        0, REG_DWORD, (BYTE*)&dw, sizeof(dw));
    dw = g_ai.use_tls      ? 1 : 0; RegSetValueExW(key, L"UseTls",      0, REG_DWORD, (BYTE*)&dw, sizeof(dw));

    RegSetValueExW(key, L"Model", 0, REG_SZ, (const BYTE*)g_ai.model,
                   (DWORD)((wcslen(g_ai.model) + 1) * sizeof(WCHAR)));
    RegSetValueExW(key, L"Host", 0, REG_SZ, (const BYTE*)g_ai.host,
                   (DWORD)((wcslen(g_ai.host) + 1) * sizeof(WCHAR)));
    RegSetValueExW(key, L"Path", 0, REG_SZ, (const BYTE*)g_ai.path,
                   (DWORD)((wcslen(g_ai.path) + 1) * sizeof(WCHAR)));

    if (g_ai.api_key[0]) {
        DATA_BLOB in, out = {0};
        in.cbData = (DWORD)(wcslen(g_ai.api_key) * sizeof(WCHAR));
        in.pbData = (BYTE*)g_ai.api_key;
        /* CRYPTPROTECT_UI_FORBIDDEN：不弹任何系统对话框 */
        if (CryptProtectData(&in, L"StartupManager API key", NULL, NULL, NULL,
                             CRYPTPROTECT_UI_FORBIDDEN, &out)) {
            RegSetValueExW(key, L"ApiKey", 0, REG_BINARY, out.pbData, out.cbData);
            LocalFree(out.pbData);
        }
    } else {
        RegDeleteValueW(key, L"ApiKey");
    }

    /* 有地址和模型名就算配置完成；密钥对本地模型是可选的 */
    g_ai.configured = (g_ai.host[0] && g_ai.path[0] && g_ai.model[0]);

    RegCloseKey(key);
    return TRUE;
}

/* ── 脱敏 ─────────────────────────────────────────────────────── */

/* 把命令行里的用户目录换成 %USERPROFILE%，避免把用户名发出去 */
static void redact(const WCHAR* src, WCHAR* out, size_t cch)
{
    sm_strcpy(out, cch, src);
    if (!g_ai.redact_paths) return;

    WCHAR profile[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;

    size_t plen = wcslen(profile);
    if (plen == 0) return;

    WCHAR tmp[SM_CMD_LEN];
    tmp[0] = L'\0';

    const WCHAR* p = src;
    size_t used = 0;
    while (*p) {
        if (_wcsnicmp(p, profile, plen) == 0) {
            sm_strcat(tmp, SM_CMD_LEN, L"%USERPROFILE%");
            p += plen;
            used = wcslen(tmp);
            continue;
        }
        used = wcslen(tmp);
        if (used + 2 >= SM_CMD_LEN) break;
        tmp[used] = *p++;
        tmp[used + 1] = L'\0';
    }
    sm_strcpy(out, cch, tmp);
}

void sm_ai_preview_item(const StartupItem* it, WCHAR* out, size_t cch)
{
    if (!it || !out || cch == 0) return;
    WCHAR cmd[SM_CMD_LEN];
    redact(it->command, cmd, SM_CMD_LEN);
    sm_strfmt(out, cch, L"%s │ %s │ %s │ %s",
              it->name,
              it->publisher[0] ? it->publisher : L"(无发布者)",
              it->source,
              cmd);
}

/* ── WinHTTP ──────────────────────────────────────────────────── */

/* 发送一次 POST，成功时把响应体（UTF-8）放进 resp，并回填 HTTP 状态码 */
static BOOL http_post(const WCHAR* host, int port, BOOL tls, const WCHAR* path,
                      const WCHAR* headers, const char* body, size_t body_len,
                      Buf* resp, DWORD* status, WCHAR* err, size_t err_cch)
{
    BOOL ok = FALSE;
    HINTERNET session = NULL, conn = NULL, req = NULL;

    session = WinHttpOpen(L"StartupManager/2.0",
                          WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        sm_strfmt(err, err_cch, L"WinHttpOpen 失败 (错误 %lu)", GetLastError());
        goto done;
    }

    /* 网络慢时给足时间：解析/连接/发送/接收 */
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 180000);

    conn = WinHttpConnect(session, host, (INTERNET_PORT)port, 0);
    if (!conn) {
        sm_strfmt(err, err_cch, L"无法连接 %s:%d (错误 %lu)", host, port, GetLastError());
        goto done;
    }

    req = WinHttpOpenRequest(conn, L"POST", path, NULL,
                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                             tls ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        sm_strfmt(err, err_cch, L"创建请求失败 (错误 %lu)", GetLastError());
        goto done;
    }

    if (!WinHttpSendRequest(req, headers, (DWORD)-1,
                            (LPVOID)body, (DWORD)body_len, (DWORD)body_len, 0)) {
        DWORD e = GetLastError();
        if (e == ERROR_WINHTTP_SECURE_FAILURE)
            sm_strcpy(err, err_cch, L"TLS 握手失败：请检查系统时间和证书，或是否有拦截 HTTPS 的软件。");
        else
            sm_strfmt(err, err_cch, L"发送请求失败 (错误 %lu)", e);
        goto done;
    }

    if (!WinHttpReceiveResponse(req, NULL)) {
        sm_strfmt(err, err_cch, L"接收响应失败 (错误 %lu)", GetLastError());
        goto done;
    }

    {
        DWORD code = 0, size = sizeof(code);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &code, &size, WINHTTP_NO_HEADER_INDEX);
        *status = code;
    }

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) {
            sm_strfmt(err, err_cch, L"读取响应失败 (错误 %lu)", GetLastError());
            goto done;
        }
        if (avail == 0) break;

        char* chunk = (char*)malloc(avail);
        if (!chunk) { sm_strcpy(err, err_cch, L"内存不足"); goto done; }

        DWORD got = 0;
        if (WinHttpReadData(req, chunk, avail, &got) && got > 0)
            buf_append(resp, chunk, got);
        free(chunk);
        if (got == 0) break;
    }
    ok = TRUE;

done:
    if (req)     WinHttpCloseHandle(req);
    if (conn)    WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return ok;
}

/* ── 提示词 ───────────────────────────────────────────────────── */

static const WCHAR* AI_SYSTEM_PROMPT =
    L"你是 Windows 开机启动项分析助手。用户会给你一批开机自启项，"
    L"每条包含序号、名称、发布者、来源位置和命令行。\n\n"
    L"对每一条给出：\n"
    L"1. what：这个程序是什么、由谁提供、开机启动它是为了做什么。一到两句话。\n"
    L"2. verdict：处置建议，只能是下面四个值之一：\n"
    L"   - keep：关闭会导致系统或关键功能异常。例如驱动配套服务、"
    L"安全软件、输入法、系统组件、显卡/声卡/触控板相关。\n"
    L"   - safe_to_disable：纯粹是自动更新器、升级检查、云同步、"
    L"启动加速器、厂商推广助手、可以用到时再手动打开的应用。关掉只影响便利性。\n"
    L"   - caution：取决于用户是否实际使用该软件，或关闭有副作用"
    L"（例如关掉后热键、同步、通知会失效）。\n"
    L"   - unknown：信息不足以判断，或看不出这是什么程序。\n"
    L"3. reason：给出该判断的具体理由，说明关闭后会失去什么。一到两句话。\n\n"
    L"要求：\n"
    L"- 全部用简体中文回答，语气平实，不要营销腔。\n"
    L"- 拿不准就用 unknown 或 caution，不要猜测。宁可保守。\n"
    L"- 名称相同但发布者不同的程序可能完全不同，以命令行路径为准。\n"
    L"- 路径里的 %USERPROFILE% 是用户主目录的占位符，属正常情况。\n"
    L"- 位于 Windows 目录下的微软自带组件，一般判为 keep。\n"
    L"- 必须为收到的每一条都返回结果，id 用输入里给的序号。";

/* OpenAI 兼容一侧不能保证支持完整的 json_schema，所以把格式要求
 * 也写进提示词，双保险。 */
static const WCHAR* AI_FORMAT_HINT =
    L"\n\n只输出一个 JSON 对象，不要任何解释文字，不要用 ``` 代码块包裹。格式：\n"
    L"{\"items\":[{\"id\":<输入里的序号>,\"what\":\"...\","
    L"\"verdict\":\"keep|safe_to_disable|caution|unknown\",\"reason\":\"...\"}]}";

/* 结构化输出：让服务端保证返回的 JSON 一定符合这个 schema，
 * 这样上面那个极简解析器就不需要处理模型自由发挥的格式。 */
static const char* AI_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
      "\"items\":{\"type\":\"array\",\"items\":{"
        "\"type\":\"object\",\"properties\":{"
          "\"id\":{\"type\":\"integer\"},"
          "\"what\":{\"type\":\"string\"},"
          "\"verdict\":{\"type\":\"string\",\"enum\":"
            "[\"keep\",\"safe_to_disable\",\"caution\",\"unknown\"]},"
          "\"reason\":{\"type\":\"string\"}"
        "},\"required\":[\"id\",\"what\",\"verdict\",\"reason\"],"
        "\"additionalProperties\":false}}"
    "},\"required\":[\"items\"],\"additionalProperties\":false}";

static AiVerdict verdict_from(const WCHAR* s)
{
    if (!s) return AI_UNKNOWN;
    if (wcscmp(s, L"keep") == 0)            return AI_KEEP;
    if (wcscmp(s, L"safe_to_disable") == 0) return AI_SAFE;
    if (wcscmp(s, L"caution") == 0)         return AI_CAUTION;
    return AI_UNKNOWN;
}

const WCHAR* sm_ai_verdict_label(AiVerdict v)
{
    switch (v) {
    case AI_SAFE:    return L"可关闭";
    case AI_KEEP:    return L"建议保留";
    case AI_CAUTION: return L"谨慎";
    case AI_UNKNOWN: return L"未知";
    case AI_FAILED:  return L"分析失败";
    default:         return L"";
    }
}

/* ── 单批请求 ─────────────────────────────────────────────────── */

static BOOL analyze_batch(const StartupItem* const* items, int base, int count,
                          AiResult* results, WCHAR* err, size_t err_cch)
{
    BOOL ok = FALSE;
    Buf body, resp;
    buf_init(&body);
    buf_init(&resp);

    JsonVal* root = NULL;
    WCHAR* wresp = NULL;

    /* ---- 把这一批拼成用户消息 ---- */
    WCHAR* user_msg = NULL;
    {
        Buf list;
        buf_init(&list);
        for (int i = 0; i < count; i++) {
            const StartupItem* it = items[base + i];
            WCHAR line[SM_CMD_LEN + 512];
            WCHAR cmd[SM_CMD_LEN];
            redact(it->command, cmd, SM_CMD_LEN);
            sm_strfmt(line, SM_CMD_LEN + 512,
                      L"%d. 名称：%s\n   发布者：%s\n   来源：%s\n   命令：%s\n",
                      base + i,
                      it->name,
                      it->publisher[0] ? it->publisher : L"(未知)",
                      it->source,
                      cmd);
            int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, NULL, 0, NULL, NULL);
            if (n > 1) {
                char* u8 = (char*)malloc((size_t)n);
                if (u8) {
                    WideCharToMultiByte(CP_UTF8, 0, line, -1, u8, n, NULL, NULL);
                    buf_puts(&list, u8);
                    free(u8);
                }
            }
        }
        int wn = MultiByteToWideChar(CP_UTF8, 0, list.data ? list.data : "", -1, NULL, 0);
        user_msg = (WCHAR*)malloc((size_t)(wn > 0 ? wn : 1) * sizeof(WCHAR));
        if (user_msg)
            MultiByteToWideChar(CP_UTF8, 0, list.data ? list.data : "", -1, user_msg, wn);
        buf_free(&list);
    }
    if (!user_msg) { sm_strcpy(err, err_cch, L"内存不足"); goto done; }

    /* ---- 请求体：两种协议 ---- */
    WCHAR headers[1024];

    if (g_ai.provider == AI_PROV_ANTHROPIC) {
        buf_puts(&body, "{\"model\":");
        buf_put_json_string(&body, g_ai.model);
        buf_puts(&body, ",\"max_tokens\":8000");

        /* Opus 5 默认开启思考。用 low effort 控制延迟和成本，
         * 而不是关闭思考——关闭思考有标签泄漏等已知问题。 */
        buf_puts(&body, ",\"output_config\":{\"effort\":\"low\",\"format\":"
                        "{\"type\":\"json_schema\",\"schema\":");
        buf_puts(&body, AI_SCHEMA);
        buf_puts(&body, "}}");

        /* 系统提示词每批都一样，标记缓存后只有首批付全价 */
        buf_puts(&body, ",\"system\":[{\"type\":\"text\",\"text\":");
        buf_put_json_string(&body, AI_SYSTEM_PROMPT);
        buf_puts(&body, ",\"cache_control\":{\"type\":\"ephemeral\"}}]");

        buf_puts(&body, ",\"messages\":[{\"role\":\"user\",\"content\":");
        buf_put_json_string(&body, user_msg);
        buf_puts(&body, "}]}");

        sm_strfmt(headers, 1024,
                  L"Content-Type: application/json\r\n"
                  L"x-api-key: %s\r\n"
                  L"anthropic-version: %s\r\n",
                  g_ai.api_key, AI_VERSION);
    } else {
        /* OpenAI 兼容：系统提示词作为第一条 system 消息 */
        WCHAR* sys = (WCHAR*)malloc((wcslen(AI_SYSTEM_PROMPT)
                                     + wcslen(AI_FORMAT_HINT) + 2) * sizeof(WCHAR));
        if (!sys) { sm_strcpy(err, err_cch, L"内存不足"); goto done; }
        wcscpy(sys, AI_SYSTEM_PROMPT);
        wcscat(sys, AI_FORMAT_HINT);

        buf_puts(&body, "{\"model\":");
        buf_put_json_string(&body, g_ai.model);
        buf_puts(&body, ",\"max_tokens\":8000,\"temperature\":0");
        /* 大多数兼容服务支持 json_object；不支持的会忽略这个字段，
         * 提示词里的格式要求仍然生效。 */
        buf_puts(&body, ",\"response_format\":{\"type\":\"json_object\"}");
        buf_puts(&body, ",\"messages\":[{\"role\":\"system\",\"content\":");
        buf_put_json_string(&body, sys);
        buf_puts(&body, "},{\"role\":\"user\",\"content\":");
        buf_put_json_string(&body, user_msg);
        buf_puts(&body, "}]}");
        free(sys);

        if (g_ai.api_key[0])
            sm_strfmt(headers, 1024,
                      L"Content-Type: application/json\r\n"
                      L"Authorization: Bearer %s\r\n", g_ai.api_key);
        else   /* 本地模型（Ollama / vLLM）通常不校验密钥 */
            sm_strcpy(headers, 1024, L"Content-Type: application/json\r\n");
    }
    free(user_msg);

    if (!body.data) { sm_strcpy(err, err_cch, L"内存不足"); goto done; }

    DWORD status = 0;
    if (!http_post(g_ai.host, g_ai.port, g_ai.use_tls, g_ai.path,
                   headers, body.data, body.len,
                   &resp, &status, err, err_cch))
        goto done;

    /* ---- 响应 ---- */
    {
        int wn = MultiByteToWideChar(CP_UTF8, 0, resp.data ? resp.data : "", -1, NULL, 0);
        wresp = (WCHAR*)malloc((size_t)(wn > 0 ? wn : 1) * sizeof(WCHAR));
        if (!wresp) { sm_strcpy(err, err_cch, L"内存不足"); goto done; }
        MultiByteToWideChar(CP_UTF8, 0, resp.data ? resp.data : "", -1, wresp, wn);
    }

    root = json_parse(wresp);

    if (status != 200) {
        const WCHAR* msg = NULL;
        JsonVal* e = json_get(root, L"error");
        if (e) msg = json_str(json_get(e, L"message"));
        if (status == 401)
            sm_strcpy(err, err_cch, L"密钥无效或已撤销 (HTTP 401)。请在设置里重新填写。");
        else if (status == 429)
            sm_strcpy(err, err_cch, L"触发速率限制 (HTTP 429)，请稍后再试。");
        else
            sm_strfmt(err, err_cch, L"接口返回 HTTP %lu：%s",
                      status, msg ? msg : L"(无错误描述)");
        goto done;
    }
    if (!root) { sm_strcpy(err, err_cch, L"无法解析接口返回的内容"); goto done; }

    /* Anthropic 的安全分类器可能拒答；此时 content 为空或不完整 */
    if (g_ai.provider == AI_PROV_ANTHROPIC) {
        const WCHAR* stop = json_str(json_get(root, L"stop_reason"));
        if (stop && wcscmp(stop, L"refusal") == 0) {
            sm_strcpy(err, err_cch,
                      L"模型拒绝分析这一批内容（安全策略）。可以跳过这批或减少条目后重试。");
            goto done;
        }
    }

    /* 取出模型输出的正文 */
    {
        const WCHAR* text = NULL;

        if (g_ai.provider == AI_PROV_ANTHROPIC) {
            /* content[] 里第一个 text 块 */
            JsonVal* content = json_get(root, L"content");
            for (int i = 0; content && i < content->count; i++) {
                JsonVal* blk = json_at(content, i);
                const WCHAR* t = json_str(json_get(blk, L"type"));
                if (t && wcscmp(t, L"text") == 0) {
                    text = json_str(json_get(blk, L"text"));
                    if (text) break;
                }
            }
        } else {
            /* choices[0].message.content */
            JsonVal* ch = json_get(root, L"choices");
            JsonVal* first = json_at(ch, 0);
            JsonVal* msg = json_get(first, L"message");
            text = json_str(json_get(msg, L"content"));
        }

        if (!text) { sm_strcpy(err, err_cch, L"接口返回里没有文本内容"); goto done; }

        /* 有些模型会把 JSON 包在 ``` 里，或前后加解释文字。
         * 截取第一个 '{' 到最后一个 '}' 之间的部分再解析。 */
        const WCHAR* lb = wcschr(text, L'{');
        const WCHAR* rb = wcsrchr(text, L'}');
        WCHAR* trimmed = NULL;
        if (lb && rb && rb > lb) {
            size_t n = (size_t)(rb - lb) + 1;
            trimmed = (WCHAR*)malloc((n + 1) * sizeof(WCHAR));
            if (trimmed) {
                memcpy(trimmed, lb, n * sizeof(WCHAR));
                trimmed[n] = L'\0';
            }
        }

        JsonVal* inner = json_parse(trimmed ? trimmed : text);
        free(trimmed);
        if (!inner) { sm_strcpy(err, err_cch, L"模型返回的 JSON 无法解析"); goto done; }

        JsonVal* arr = json_get(inner, L"items");
        for (int i = 0; arr && i < arr->count; i++) {
            JsonVal* o = json_at(arr, i);
            JsonVal* jid = json_get(o, L"id");
            if (!jid || jid->type != JV_NUM) continue;

            int id = (int)jid->num;
            if (id < base || id >= base + count) continue;   /* 越界的 id 丢弃 */

            AiResult* r = &results[id];
            r->verdict = verdict_from(json_str(json_get(o, L"verdict")));
            sm_strcpy(r->what,   SM_AI_REASON_LEN, json_str(json_get(o, L"what")));
            sm_strcpy(r->reason, SM_AI_REASON_LEN, json_str(json_get(o, L"reason")));
        }
        json_free(inner);
    }
    ok = TRUE;

done:
    free(wresp);
    json_free(root);
    buf_free(&body);
    buf_free(&resp);
    return ok;
}

/* ── 对外入口 ─────────────────────────────────────────────────── */

BOOL sm_ai_analyze(const StartupItem* const* items, int count,
                   AiResult* results,
                   AiProgressFn progress, void* ctx,
                   WCHAR* err, size_t err_cch)
{
    if (err && err_cch) err[0] = L'\0';

    /* 本地模型（Ollama / vLLM）通常不需要密钥，所以只强制要求
     * 地址和模型名；远程服务缺密钥会在第一次请求时收到 401。 */
    if (!g_ai.host[0] || !g_ai.path[0] || !g_ai.model[0]) {
        sm_strcpy(err, err_cch, L"尚未配置服务商地址或模型名。");
        return FALSE;
    }
    if (!g_ai.consented) {
        sm_strcpy(err, err_cch, L"尚未确认发送内容。");
        return FALSE;
    }
    if (count <= 0) {
        sm_strcpy(err, err_cch, L"没有需要分析的项目。");
        return FALSE;
    }

    for (int i = 0; i < count; i++) {
        results[i].verdict = AI_NONE;
        results[i].what[0] = results[i].reason[0] = L'\0';
    }

    int failed_batches = 0;
    WCHAR last_err[512] = {0};

    for (int base = 0; base < count; base += AI_BATCH) {
        int n = count - base;
        if (n > AI_BATCH) n = AI_BATCH;

        WCHAR berr[512] = {0};
        if (!analyze_batch(items, base, n, results, berr, 512)) {
            failed_batches++;
            sm_strcpy(last_err, 512, berr);
            for (int i = base; i < base + n; i++)
                if (results[i].verdict == AI_NONE) results[i].verdict = AI_FAILED;

            /* 密钥错误没必要继续烧后面的批次 */
            if (wcsstr(berr, L"401")) {
                sm_strcpy(err, err_cch, berr);
                return FALSE;
            }
        }

        if (progress && !progress(base + n, count, ctx)) {
            sm_strcpy(err, err_cch, L"已取消。");
            return FALSE;
        }
    }

    if (failed_batches > 0) {
        sm_strfmt(err, err_cch, L"%d 批分析失败，最后一次的原因：%s",
                  failed_batches, last_err);
        /* 部分成功也算成功，界面上失败的条目会显示「分析失败」 */
    }
    return TRUE;
}
