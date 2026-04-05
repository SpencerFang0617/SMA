#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <locale.h>
#include <curl/curl.h>
#include <cjson/cJSON.h>
#include "tool_interface.h"

// ========== 跨平台巨集設定 ==========
#if defined(_WIN32) || defined(__MSYS__) || defined(__CYGWIN__)
    #include <windows.h>
    #define SLEEP_MS(ms) Sleep(ms)
    #define EXECUTABLE_NAME "agent.exe"
    #define NEW_EXECUTABLE_NAME "agent_new.exe"
    #define RUN_WORKER_CMD  ".\\agent.exe --worker"
    #define RUN_NEW_VERSION_CMD ".\\agent_new.exe"
    #define DELETE_CMD "del /f /q"
    #define NEW_EXE_FMT "agent_new.exe"
#elif defined(__linux__)
    #include <unistd.h>
    #define SLEEP_MS(ms) usleep((ms) * 1000)
    #define EXECUTABLE_NAME "./agent"
    #define NEW_EXECUTABLE_NAME "./agent_new"
    #define RUN_WORKER_CMD  "./agent --worker"
    #define RUN_NEW_VERSION_CMD "./agent_new"
    #define DELETE_CMD "rm -f"
    #define NEW_EXE_FMT "agent_new"
#else
    #error "Unsupported OS"
#endif

#define MAX_HISTORY            40
#define MAX_FACTS              50
#define MAX_CONVERSATION_TURNS 20
#define MAX_COMPILE_RETRIES     5

// ========== 外部工具註冊表 (由 build 腳本自動產生) ==========
extern ToolDefinition *g_all_tools[];
extern int g_tool_count;

// ========== 設定檔結構 ==========
typedef struct {
    char   endpoint[512];
    char   api_key[256];
    char   model[128];
    int    max_tokens;
    double temperature;
    char   system_prompt[4096];
    char   compile_cmd[256];
    char   compile_flags[256];
} Config;

static Config g_config;

// ========== 記憶結構 ==========
typedef struct {
    char  role[32];
    char *content;
} HistoryEntry;

typedef struct {
    HistoryEntry history[MAX_HISTORY];
    int   history_count;
    char *facts[MAX_FACTS];
    int   fact_count;
    int   iteration_count;
} Memory;

static Memory g_memory;

// ========== HTTP 回應結構 ==========
struct MemoryStruct {
    char  *memory;
    size_t size;
};

// ====================================================================
//                          通用輔助函式
// ====================================================================

static void init_console_encoding(void) {
#if defined(_WIN32) || defined(__MSYS__) || defined(__CYGWIN__)
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
    setlocale(LC_ALL, ".UTF-8");
}

static bool is_space_char(char c) {
    return c == ' ' || c == '\t' || c == '\r' ||
           c == '\n' || c == '\f' || c == '\v';
}

static const char *skip_leading_spaces(const char *s) {
    while (s && *s && is_space_char(*s)) s++;
    return s;
}

static char *duplicate_string(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, s, len + 1);
    return copy;
}

static char *read_file_to_string(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0) { fclose(f); return NULL; }
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    fread(buf, 1, (size_t)len, f);
    buf[len] = '\0';
    fclose(f);
    return buf;
}

// ====================================================================
//                           設定檔系統
// ====================================================================

static bool load_config(const char *path) {
    /* 設定預設值 */
    strncpy(g_config.endpoint, "http://localhost:1234/v1/chat/completions",
            sizeof(g_config.endpoint) - 1);
    g_config.api_key[0]  = '\0';
    strncpy(g_config.model, "gemma-3-4b-it-qat", sizeof(g_config.model) - 1);
    g_config.max_tokens   = 4096;
    g_config.temperature  = 0.7;
    strncpy(g_config.system_prompt,
            "你是一個 C 語言自我進化 Agent。請輸出完整可編譯的 C 代碼。",
            sizeof(g_config.system_prompt) - 1);
    strncpy(g_config.compile_cmd,   "gcc",  sizeof(g_config.compile_cmd) - 1);
    strncpy(g_config.compile_flags, "-Wall", sizeof(g_config.compile_flags) - 1);

    char *json_str = read_file_to_string(path);
    if (!json_str) {
        fprintf(stderr, "[Config] 無法讀取設定檔: %s，使用預設值\n", path);
        return true;
    }

    cJSON *root = cJSON_Parse(json_str);
    free(json_str);
    if (!root) {
        fprintf(stderr, "[Config] JSON 解析失敗\n");
        return false;
    }

    cJSON *api = cJSON_GetObjectItemCaseSensitive(root, "api");
    if (api) {
        cJSON *v;
        v = cJSON_GetObjectItemCaseSensitive(api, "endpoint");
        if (cJSON_IsString(v))
            strncpy(g_config.endpoint, v->valuestring, sizeof(g_config.endpoint) - 1);
        v = cJSON_GetObjectItemCaseSensitive(api, "api_key");
        if (cJSON_IsString(v))
            strncpy(g_config.api_key, v->valuestring, sizeof(g_config.api_key) - 1);
        v = cJSON_GetObjectItemCaseSensitive(api, "model");
        if (cJSON_IsString(v))
            strncpy(g_config.model, v->valuestring, sizeof(g_config.model) - 1);
        v = cJSON_GetObjectItemCaseSensitive(api, "max_tokens");
        if (cJSON_IsNumber(v)) g_config.max_tokens = v->valueint;
        v = cJSON_GetObjectItemCaseSensitive(api, "temperature");
        if (cJSON_IsNumber(v)) g_config.temperature = v->valuedouble;
    }

    cJSON *sp = cJSON_GetObjectItemCaseSensitive(root, "system_prompt");
    if (cJSON_IsString(sp))
        strncpy(g_config.system_prompt, sp->valuestring,
                sizeof(g_config.system_prompt) - 1);

    cJSON *cc = cJSON_GetObjectItemCaseSensitive(root, "compile_cmd");
    if (cJSON_IsString(cc))
        strncpy(g_config.compile_cmd, cc->valuestring,
                sizeof(g_config.compile_cmd) - 1);

    cJSON *cf = cJSON_GetObjectItemCaseSensitive(root, "compile_flags");
    if (cJSON_IsString(cf))
        strncpy(g_config.compile_flags, cf->valuestring,
                sizeof(g_config.compile_flags) - 1);

    cJSON_Delete(root);
    printf("[Config] 設定載入成功: model=%s, endpoint=%s\n",
           g_config.model, g_config.endpoint);
    return true;
}

// ====================================================================
//                            記憶系統
// ====================================================================

static bool load_memory(const char *path) {
    memset(&g_memory, 0, sizeof(g_memory));

    char *json_str = read_file_to_string(path);
    if (!json_str) {
        printf("[Memory] 未找到記憶檔，使用空白記憶\n");
        return true;
    }

    cJSON *root = cJSON_Parse(json_str);
    free(json_str);
    if (!root) {
        fprintf(stderr, "[Memory] JSON 解析失敗，使用空白記憶\n");
        return true;
    }

    cJSON *history = cJSON_GetObjectItemCaseSensitive(root, "conversation_history");
    if (cJSON_IsArray(history)) {
        int count = cJSON_GetArraySize(history);
        if (count > MAX_HISTORY) count = MAX_HISTORY;
        for (int i = 0; i < count; i++) {
            cJSON *entry   = cJSON_GetArrayItem(history, i);
            cJSON *role    = cJSON_GetObjectItemCaseSensitive(entry, "role");
            cJSON *content = cJSON_GetObjectItemCaseSensitive(entry, "content");
            if (cJSON_IsString(role) && cJSON_IsString(content)) {
                strncpy(g_memory.history[g_memory.history_count].role,
                        role->valuestring,
                        sizeof(g_memory.history[0].role) - 1);
                g_memory.history[g_memory.history_count].content =
                    duplicate_string(content->valuestring);
                g_memory.history_count++;
            }
        }
    }

    cJSON *facts = cJSON_GetObjectItemCaseSensitive(root, "facts");
    if (cJSON_IsArray(facts)) {
        int count = cJSON_GetArraySize(facts);
        if (count > MAX_FACTS) count = MAX_FACTS;
        for (int i = 0; i < count; i++) {
            cJSON *fact = cJSON_GetArrayItem(facts, i);
            if (cJSON_IsString(fact)) {
                g_memory.facts[g_memory.fact_count] =
                    duplicate_string(fact->valuestring);
                g_memory.fact_count++;
            }
        }
    }

    cJSON *iter = cJSON_GetObjectItemCaseSensitive(root, "iteration_count");
    if (cJSON_IsNumber(iter))
        g_memory.iteration_count = iter->valueint;

    cJSON_Delete(root);
    printf("[Memory] 記憶載入成功: %d 筆歷史, %d 筆事實, 第 %d 次迭代\n",
           g_memory.history_count, g_memory.fact_count,
           g_memory.iteration_count);
    return true;
}

static bool save_memory(const char *path) {
    cJSON *root = cJSON_CreateObject();

    cJSON *history = cJSON_CreateArray();
    for (int i = 0; i < g_memory.history_count; i++) {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "role", g_memory.history[i].role);
        cJSON_AddStringToObject(entry, "content",
            g_memory.history[i].content ? g_memory.history[i].content : "");
        cJSON_AddItemToArray(history, entry);
    }
    cJSON_AddItemToObject(root, "conversation_history", history);

    cJSON *facts = cJSON_CreateArray();
    for (int i = 0; i < g_memory.fact_count; i++) {
        if (g_memory.facts[i])
            cJSON_AddItemToArray(facts, cJSON_CreateString(g_memory.facts[i]));
    }
    cJSON_AddItemToObject(root, "facts", facts);

    cJSON_AddNumberToObject(root, "iteration_count", g_memory.iteration_count);

    char *json_str = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json_str) return false;

    FILE *f = fopen(path, "w");
    if (!f) { free(json_str); return false; }
    fputs(json_str, f);
    fclose(f);
    free(json_str);

    printf("[Memory] 記憶已儲存至 %s\n", path);
    return true;
}

static void append_to_history(const char *role, const char *content) {
    if (g_memory.history_count >= MAX_HISTORY) {
        int keep_from = MAX_HISTORY / 2;
        for (int i = 0; i < keep_from; i++)
            free(g_memory.history[i].content);
        memmove(g_memory.history,
                g_memory.history + keep_from,
                sizeof(HistoryEntry) * (size_t)(MAX_HISTORY - keep_from));
        g_memory.history_count -= keep_from;
    }
    strncpy(g_memory.history[g_memory.history_count].role,
            role, sizeof(g_memory.history[0].role) - 1);
    g_memory.history[g_memory.history_count].role[sizeof(g_memory.history[0].role) - 1] = '\0';
    g_memory.history[g_memory.history_count].content = duplicate_string(content);
    g_memory.history_count++;
}

static void add_fact(const char *fact) {
    if (g_memory.fact_count >= MAX_FACTS) {
        free(g_memory.facts[0]);
        memmove(g_memory.facts, g_memory.facts + 1,
                sizeof(char *) * (MAX_FACTS - 1));
        g_memory.fact_count--;
    }
    g_memory.facts[g_memory.fact_count] = duplicate_string(fact);
    g_memory.fact_count++;
}

static void free_memory(void) {
    for (int i = 0; i < g_memory.history_count; i++)
        free(g_memory.history[i].content);
    for (int i = 0; i < g_memory.fact_count; i++)
        free(g_memory.facts[i]);
    memset(&g_memory, 0, sizeof(g_memory));
}

// ====================================================================
//                     JSON / 模型輸出處理
// ====================================================================

static char *extract_model_content(const char *response_json) {
    cJSON *root = cJSON_Parse(response_json);
    if (!root) return NULL;

    char  *result = NULL;
    cJSON *item   = NULL;

    const char *top_fields[] = {"output", "response", "text", "content"};
    for (size_t i = 0; i < sizeof(top_fields) / sizeof(top_fields[0]); i++) {
        item = cJSON_GetObjectItemCaseSensitive(root, top_fields[i]);
        if (cJSON_IsString(item) && item->valuestring) {
            result = duplicate_string(item->valuestring);
            break;
        }
        if (cJSON_IsArray(item)) {
            cJSON *first = cJSON_GetArrayItem(item, 0);
            if (first) {
                cJSON *ct = cJSON_GetObjectItemCaseSensitive(first, "content");
                if (cJSON_IsString(ct) && ct->valuestring)
                    { result = duplicate_string(ct->valuestring); break; }
                cJSON *tx = cJSON_GetObjectItemCaseSensitive(first, "text");
                if (cJSON_IsString(tx) && tx->valuestring)
                    { result = duplicate_string(tx->valuestring); break; }
            }
        }
    }

    if (!result) {
        cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
        cJSON *first   = cJSON_IsArray(choices)
                             ? cJSON_GetArrayItem(choices, 0) : NULL;
        if (first) {
            cJSON *msg = cJSON_GetObjectItemCaseSensitive(first, "message");
            cJSON *c   = msg ? cJSON_GetObjectItemCaseSensitive(msg, "content")
                             : NULL;
            if (cJSON_IsString(c) && c->valuestring) {
                result = duplicate_string(c->valuestring);
            } else {
                cJSON *t = cJSON_GetObjectItemCaseSensitive(first, "text");
                if (cJSON_IsString(t) && t->valuestring)
                    result = duplicate_string(t->valuestring);
            }
        }
    }

    cJSON_Delete(root);
    return result;
}

// ====================================================================
//                      C 程式碼過濾與注入
// ====================================================================

static bool starts_with_keyword(const char *line, const char *kw) {
    size_t n = strlen(kw);
    if (strncmp(line, kw, n) != 0) return false;
    char next = line[n];
    return next == '\0' || is_space_char(next) || next == '(';
}

static bool is_probably_c_code_line(const char *line) {
    const char *p = skip_leading_spaces(line);
    if (*p == '\0') return true;
    if (strncmp(p, "```", 3) == 0) return false;
    if (*p == '#' || strncmp(p, "//", 2) == 0 ||
        strncmp(p, "/*", 2) == 0 || *p == '*' ||
        strncmp(p, "*/", 2) == 0)
        return true;
    if (*p == '{' || *p == '}') return true;

    const char *keywords[] = {
        "int","void","char","float","double","long","short","bool",
        "if","else","for","while","do","switch","case","default",
        "break","continue","return","typedef","struct","enum","union",
        "static","extern","const","unsigned","signed","sizeof"
    };
    for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
        if (starts_with_keyword(p, keywords[i])) return true;
    }
    if (strchr(p, ';') || strchr(p, '{') || strchr(p, '}') ||
        strchr(p, '=') || strchr(p, '('))
        return true;
    return false;
}

static char *filter_c_code_only(const char *raw_text) {
    size_t src_len = strlen(raw_text);
    char *work = (char *)malloc(src_len + 1);
    char *out  = (char *)malloc(src_len + 1);
    if (!work || !out) { free(work); free(out); return NULL; }

    memcpy(work, raw_text, src_len + 1);
    out[0] = '\0';

    bool   in_code_fence = false;
    size_t out_len       = 0;

    for (char *line = strtok(work, "\n"); line; line = strtok(NULL, "\n")) {
        const char *trim = skip_leading_spaces(line);
        if (strncmp(trim, "```", 3) == 0) {
            in_code_fence = !in_code_fence;
            continue;
        }
        if (!in_code_fence && !is_probably_c_code_line(line)) continue;

        size_t line_len = strlen(line);
        if (out_len + line_len + 2 > src_len + 1) break;
        memcpy(out + out_len, line, line_len);
        out_len += line_len;
        out[out_len++] = '\n';
        out[out_len]   = '\0';
    }
    free(work);

    if (!strstr(out, "main(") || !strchr(out, '{') || !strchr(out, '}')) {
        free(out);
        return NULL;
    }
    return out;
}

static char *inject_utf8_bootstrap(const char *code) {
    const char *utf8_snippet =
        "    #ifdef _WIN32\n"
        "    SetConsoleOutputCP(65001);\n"
        "    SetConsoleCP(65001);\n"
        "    #endif\n";
    const char *windows_include = "#include <windows.h>\n";
    const char *locale_include  = "#include <locale.h>\n";

    bool has_windows_h = (strstr(code, "<windows.h>") != NULL);
    bool has_locale_h  = (strstr(code, "<locale.h>")  != NULL);

    const char *main_pos = strstr(code, "main(");
    if (!main_pos) return duplicate_string(code);
    const char *brace = strchr(main_pos, '{');
    if (!brace)    return duplicate_string(code);

    size_t insert_offset  = (size_t)(brace - code) + 1;
    size_t code_len       = strlen(code);
    size_t snippet_len    = strlen(utf8_snippet);
    size_t extra_includes = 0;
    if (!has_windows_h) extra_includes += strlen(windows_include);
    if (!has_locale_h)  extra_includes += strlen(locale_include);

    char *result = (char *)malloc(code_len + snippet_len + extra_includes + 4);
    if (!result) return NULL;

    size_t pos = 0;
    if (!has_windows_h) {
        memcpy(result + pos, windows_include, strlen(windows_include));
        pos += strlen(windows_include);
    }
    if (!has_locale_h) {
        memcpy(result + pos, locale_include, strlen(locale_include));
        pos += strlen(locale_include);
    }
    memcpy(result + pos, code, insert_offset);
    pos += insert_offset;
    result[pos++] = '\n';
    memcpy(result + pos, utf8_snippet, snippet_len);
    pos += snippet_len;
    memcpy(result + pos, code + insert_offset, code_len - insert_offset);
    pos += code_len - insert_offset;
    result[pos] = '\0';
    return result;
}

// ====================================================================
//                         HTTP 回呼
// ====================================================================

static size_t WriteMemoryCallback(void *contents, size_t size,
                                  size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    struct MemoryStruct *mem = (struct MemoryStruct *)userp;

    char *ptr = (char *)realloc(mem->memory, mem->size + realsize + 1);
    if (!ptr) {
        fprintf(stderr, "[Error] realloc failed\n");
        return 0;
    }
    mem->memory = ptr;
    memcpy(mem->memory + mem->size, contents, realsize);
    mem->size += realsize;
    mem->memory[mem->size] = '\0';
    return realsize;
}

// ====================================================================
//                        LLM API 呼叫
// ====================================================================

/* 判斷端點是否為 OpenAI 相容格式 (/v1/chat/completions) */
static bool is_openai_endpoint(const char *url) {
    return strstr(url, "/chat/completions") != NULL;
}

/*
 * 將 messages 陣列轉換為 LM Studio 原生格式的 JSON 字串。
 * LM Studio /api/v1/chat 需要 { model, system_prompt, input }
 * 多輪對話被展平為帶角色標記的單一 input 字串。
 */
static char *build_lmstudio_payload(cJSON *messages) {
    char *sys_prompt = NULL;
    size_t input_cap = 1024;
    size_t input_len = 0;
    char  *input_buf = (char *)malloc(input_cap);
    if (!input_buf) return NULL;
    input_buf[0] = '\0';

    int count = cJSON_GetArraySize(messages);
    for (int i = 0; i < count; i++) {
        cJSON *entry   = cJSON_GetArrayItem(messages, i);
        cJSON *role    = cJSON_GetObjectItemCaseSensitive(entry, "role");
        cJSON *content = cJSON_GetObjectItemCaseSensitive(entry, "content");
        if (!cJSON_IsString(role) || !cJSON_IsString(content)) continue;

        const char *r = role->valuestring;
        const char *c = content->valuestring;

        if (strcmp(r, "system") == 0) {
            free(sys_prompt);
            sys_prompt = duplicate_string(c);
            continue;
        }

        /* 展平: [user] ... / [assistant] ... */
        size_t needed = strlen(r) + strlen(c) + 8;
        while (input_len + needed >= input_cap) {
            input_cap *= 2;
            char *tmp = (char *)realloc(input_buf, input_cap);
            if (!tmp) { free(input_buf); free(sys_prompt); return NULL; }
            input_buf = tmp;
        }
        input_len += (size_t)snprintf(input_buf + input_len,
                                      input_cap - input_len,
                                      "[%s] %s\n", r, c);
    }

    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "model", g_config.model);
    cJSON_AddStringToObject(req, "system_prompt",
                            sys_prompt ? sys_prompt : "");
    cJSON_AddStringToObject(req, "input", input_buf);
    //cJSON_AddNumberToObject(req, "max_tokens", g_config.max_tokens);
    cJSON_AddNumberToObject(req, "temperature", g_config.temperature);

    char *json_str = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    free(sys_prompt);
    free(input_buf);
    return json_str;
}

static char *call_llm_api(cJSON *messages) {
    struct MemoryStruct chunk;
    chunk.memory = (char *)malloc(1);
    chunk.size   = 0;
    char *result = NULL;

    CURL *curl = curl_easy_init();
    if (!curl) { free(chunk.memory); return NULL; }

    /* 依端點格式選擇 payload 結構 */
    char *json_str = NULL;
    if (is_openai_endpoint(g_config.endpoint)) {
        char *messages_str = cJSON_PrintUnformatted(messages);
        if (!messages_str) {
            curl_easy_cleanup(curl); free(chunk.memory); return NULL;
        }
        size_t json_cap = strlen(messages_str) + strlen(g_config.model) + 256;
        json_str = (char *)malloc(json_cap);
        snprintf(json_str, json_cap,
                 "{\"model\":\"%s\",\"messages\":%s,"
                 "\"max_tokens\":%d,\"temperature\":%.2f}",
                 g_config.model, messages_str,
                 g_config.max_tokens, g_config.temperature);
        free(messages_str);
    } else {
        json_str = build_lmstudio_payload(messages);
    }

    if (!json_str) {
        curl_easy_cleanup(curl); free(chunk.memory); return NULL;
    }

    curl_easy_setopt(curl, CURLOPT_URL, g_config.endpoint);

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (g_config.api_key[0] != '\0') {
        char auth_hdr[300];
        snprintf(auth_hdr, sizeof(auth_hdr),
                 "Authorization: Bearer %s", g_config.api_key);
        headers = curl_slist_append(headers, auth_hdr);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_str);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteMemoryCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &chunk);

    printf("[API] 發送請求至 %s ...\n", g_config.endpoint);
    CURLcode res = curl_easy_perform(curl);

    if (res == CURLE_OK) {
        printf("[API] 收到回應 (%lu bytes)\n", (unsigned long)chunk.size);
        result = extract_model_content(chunk.memory);
        if (!result)
            fprintf(stderr, "[API] 無法解析模型回應\n");
    } else {
        fprintf(stderr, "[API] 請求失敗: %s\n", curl_easy_strerror(res));
    }

    free(json_str);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(chunk.memory);
    return result;
}

// ====================================================================
//                        MCP 工具調度
// ====================================================================

static char *build_tools_prompt(void) {
    size_t cap = 4096;
    char  *prompt = (char *)malloc(cap);
    if (!prompt) return NULL;

    int pos = 0;
    pos += snprintf(prompt + pos, cap - (size_t)pos,
                    "\n\n=== 可用工具列表 ===\n");

    for (int i = 0; i < g_tool_count && g_all_tools[i]; i++) {
        pos += snprintf(prompt + pos, cap - (size_t)pos,
            "\n%d. %s\n   描述: %s\n   參數: %s\n",
            i + 1, g_all_tools[i]->name,
            g_all_tools[i]->description,
            g_all_tools[i]->params_schema);
    }

    pos += snprintf(prompt + pos, cap - (size_t)pos,
        "\n=== 工具使用方式 ===\n"
        "要使用工具，請在回應中加入：\n"
        "[TOOL_CALL]{\"name\":\"工具名稱\",\"params\":{...}}[/TOOL_CALL]\n\n"
        "當你完成所有工具使用並準備輸出最終 C 代碼時，"
        "直接輸出程式碼，不要加任何工具標記。\n");

    return prompt;
}

static bool parse_tool_call(const char *text,
                            char *name, size_t name_sz,
                            char *params, size_t params_sz) {
    const char *start = strstr(text, "[TOOL_CALL]");
    const char *end   = strstr(text, "[/TOOL_CALL]");
    if (!start || !end || end <= start) return false;

    start += strlen("[TOOL_CALL]");
    size_t json_len = (size_t)(end - start);

    char *json_str = (char *)malloc(json_len + 1);
    if (!json_str) return false;
    memcpy(json_str, start, json_len);
    json_str[json_len] = '\0';

    cJSON *call = cJSON_Parse(json_str);
    free(json_str);
    if (!call) return false;

    cJSON *name_item   = cJSON_GetObjectItemCaseSensitive(call, "name");
    cJSON *params_item = cJSON_GetObjectItemCaseSensitive(call, "params");

    if (!cJSON_IsString(name_item)) {
        cJSON_Delete(call);
        return false;
    }

    strncpy(name, name_item->valuestring, name_sz - 1);
    name[name_sz - 1] = '\0';

    if (params_item) {
        char *ps = cJSON_PrintUnformatted(params_item);
        strncpy(params, ps, params_sz - 1);
        params[params_sz - 1] = '\0';
        free(ps);
    } else {
        strncpy(params, "{}", params_sz - 1);
    }

    cJSON_Delete(call);
    return true;
}

static char *dispatch_tool_call(const char *name, const char *params_json) {
    for (int i = 0; i < g_tool_count && g_all_tools[i]; i++) {
        if (strcmp(g_all_tools[i]->name, name) == 0) {
            printf("[MCP] 執行工具: %s\n", name);
            ToolResult tr = g_all_tools[i]->execute(params_json);

            size_t out_len = (tr.output ? strlen(tr.output) : 0) + 128;
            char  *output  = (char *)malloc(out_len);
            snprintf(output, out_len,
                     "[Tool Result - %s (%s)]\n%s",
                     name,
                     tr.success == 0 ? "success" : "error",
                     tr.output ? tr.output : "");
            free(tr.output);
            return output;
        }
    }

    char *msg = (char *)malloc(256);
    snprintf(msg, 256, "[Error] 未知工具: %s", name);
    return msg;
}

// ====================================================================
//                         編譯輔助
// ====================================================================

static int compile_and_capture_errors(char *error_buffer,
                                      size_t buffer_size) {
    char cmd[1024];
#if defined(_WIN32) || defined(__MSYS__) || defined(__CYGWIN__)
    snprintf(cmd, sizeof(cmd), "%s %s agent_new.c -o %s 2>&1",
             g_config.compile_cmd, g_config.compile_flags, NEW_EXE_FMT);
#else
    snprintf(cmd, sizeof(cmd), "%s %s agent_new.c -o %s 2>&1",
             g_config.compile_cmd, g_config.compile_flags, NEW_EXE_FMT);
#endif

    FILE *fp = popen(cmd, "r");
    if (!fp) {
        snprintf(error_buffer, buffer_size, "Failed to run popen.");
        return -1;
    }

    error_buffer[0] = '\0';
    char line[256];
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strlen(error_buffer) + strlen(line) < buffer_size)
            strcat(error_buffer, line);
    }
    return pclose(fp);
}

// ====================================================================
//                      Agent 對話迴圈
// ====================================================================

static void add_json_message(cJSON *messages, const char *role,
                             const char *content) {
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", role);
    cJSON_AddStringToObject(msg, "content", content);
    cJSON_AddItemToArray(messages, msg);
}

static bool agent_conversation_loop(void) {
    printf("[Agent] 啟動對話迴圈...\n");

    curl_global_init(CURL_GLOBAL_ALL);

    cJSON *messages = cJSON_CreateArray();

    /* ---- 系統提示 (含工具列表) ---- */
    char *tools_prompt = build_tools_prompt();
    size_t sys_len = strlen(g_config.system_prompt)
                   + (tools_prompt ? strlen(tools_prompt) : 0) + 16;
    char *full_system = (char *)malloc(sys_len);
    snprintf(full_system, sys_len, "%s%s",
             g_config.system_prompt,
             tools_prompt ? tools_prompt : "");
    add_json_message(messages, "system", full_system);
    free(full_system);
    free(tools_prompt);

    /* ---- 加入記憶中的歷史對話 ---- */
    for (int i = 0; i < g_memory.history_count; i++) {
        if (g_memory.history[i].content)
            add_json_message(messages, g_memory.history[i].role,
                             g_memory.history[i].content);
    }

    /* ---- 組合已知事實與任務 (合併為單一 user 訊息以符合 API 規則) ---- */
    char facts_buffer[2048] = "";
    if (g_memory.fact_count > 0) {
        int fpos = snprintf(facts_buffer, sizeof(facts_buffer), "已知事實：\n");
        for (int i = 0; i < g_memory.fact_count; i++) {
            fpos += snprintf(facts_buffer + fpos, sizeof(facts_buffer) - fpos,
                            "- %s\n", g_memory.facts[i]);
        }
    }

    char *goal_content = read_file_to_string("goal.txt");
    char task_msg[4096];

    if (goal_content) {
        snprintf(task_msg, sizeof(task_msg),
                "%s\n這是第 %d 次迭代。請閱讀以下目標並升級你自己的程式碼：\n"
                "=== 任務目標 ===\n%s\n===============\n"
                "請根據上述目標，輸出升級後的完整、可編譯的 C 語言程式碼。",
                facts_buffer,
                g_memory.iteration_count + 1,
                goal_content);
        free(goal_content);
    } else {
        snprintf(task_msg, sizeof(task_msg),
                "%s\n這是第 %d 次迭代。目前沒有具體目標，請稍微優化你現有的程式碼，"
                "或加一個會印出 '[Agent V%d] 成功由 AI 生成！' 的 printf。",
                facts_buffer,
                g_memory.iteration_count + 1,
                g_memory.iteration_count + 2);
    }

    // 只呼叫一次 add_json_message，避免打破 User/Assistant 交替規則
    add_json_message(messages, "user", task_msg);


    bool success         = false;
    int  compile_retries = MAX_COMPILE_RETRIES;

    for (int turn = 0; turn < MAX_CONVERSATION_TURNS; turn++) {
        printf("[Agent] 對話輪次 %d/%d\n", turn + 1, MAX_CONVERSATION_TURNS);

        char *response = call_llm_api(messages);
        if (!response) {
            fprintf(stderr, "[Agent] API 呼叫失敗\n");
            break;
        }

        add_json_message(messages, "assistant", response);

        /* 檢查是否為工具調用 */
        char tool_name[64], tool_params[2048];
        if (parse_tool_call(response, tool_name, sizeof(tool_name),
                            tool_params, sizeof(tool_params))) {
            printf("[Agent] AI 要求調用工具: %s\n", tool_name);
            char *tool_result = dispatch_tool_call(tool_name, tool_params);
            add_json_message(messages, "user", tool_result);

            append_to_history("assistant", response);
            append_to_history("user", tool_result);
            free(tool_result);
            free(response);
            continue;
        }

        /* 嘗試提取 C 程式碼 */
        char *code = filter_c_code_only(response);
        if (!code) {
            printf("[Agent] 回應不含有效 C 程式碼，請 AI 重試\n");
            add_json_message(messages, "user",
                "你的回應不包含有效的 C 程式碼（需要含 main 函式）。"
                "請重新輸出完整可編譯的 C 代碼。");
            free(response);
            continue;
        }

        char *final_code = inject_utf8_bootstrap(code);
        free(code);
        if (!final_code) { free(response); continue; }

        /* 寫入 agent_new.c */
        FILE *out = fopen("agent_new.c", "w");
        if (out) {
            fprintf(out, "/* AI Generated - Iteration %d */\n%s\n",
                    g_memory.iteration_count + 1, final_code);
            fclose(out);
            printf("[Agent] 已寫入 agent_new.c\n");
        } else {
            fprintf(stderr, "[Agent] 無法寫入 agent_new.c\n");
            free(final_code);
            free(response);
            break;
        }
        free(final_code);

        /* 嘗試編譯 */
        char gcc_logs[4096];
        int  status = compile_and_capture_errors(gcc_logs, sizeof(gcc_logs));

        if (status == 0) {
            printf("[Agent] 編譯成功！\n");
            append_to_history("assistant", response);
            g_memory.iteration_count++;

            char fact_buf[128];
            snprintf(fact_buf, sizeof(fact_buf),
                     "第 %d 次迭代編譯成功", g_memory.iteration_count);
            add_fact(fact_buf);
            save_memory("memory.json");

            success = true;
            free(response);
            break;
        }

        compile_retries--;
        printf("[Agent] 編譯失敗 (剩餘重試: %d)\n%s\n",
               compile_retries, gcc_logs);

        if (compile_retries <= 0) { free(response); break; }

        char feedback[8192];
        snprintf(feedback, sizeof(feedback),
                 "編譯失敗，GCC 錯誤日誌如下：\n%s\n"
                 "請修正錯誤並重新輸出完整的 C 代碼。", gcc_logs);
        add_json_message(messages, "user", feedback);
        free(response);
    }

    if (!success)
        save_memory("memory.json");

    cJSON_Delete(messages);
    curl_global_cleanup();
    return success;
}

// ====================================================================
//                    Agent Worker (子進程)
// ====================================================================

static void run_agent_worker(void) {
    printf("------------------------------------\n");
    printf("[Agent] Worker 進程啟動。\n");

    if (!load_config("config.json")) {
        fprintf(stderr, "[Agent] 無法載入設定檔，退出\n");
        exit(1);
    }
    load_memory("memory.json");

    if (agent_conversation_loop()) {
        printf("[Agent] 成功！準備退出並交由 Watchdog 進行替換。\n");
        free_memory();
        exit(0);
    }

    printf("[Agent] 對話迴圈失敗，退出\n");
    free_memory();
    exit(1);
}

// ====================================================================
//                    Watchdog (父進程)
// ====================================================================

static void run_watchdog(void) {
    printf("[Watchdog] 啟動。開始監控 Agent...\n");

    while (1) {
        int status = system(RUN_WORKER_CMD);

        if (status == 0) {
            printf("[Watchdog] 偵測到 Agent 正常退出 (Exit 0)。"
                   "準備檢查新版本...\n");

            FILE *f = fopen(NEW_EXECUTABLE_NAME, "rb");
            if (f) {
                fclose(f);
                printf("[Watchdog] 發現新版本執行檔，正在啟動驗證...\n");

                int new_status = system(RUN_NEW_VERSION_CMD);

                if (new_status == 0) {
                    printf("[Watchdog] 新版本執行成功 (Exit 0)，升級完成！\n");

                    char cmd_buf[256];
                    snprintf(cmd_buf, sizeof(cmd_buf),
                             "%s %s", DELETE_CMD, NEW_EXECUTABLE_NAME);
                    system(cmd_buf);
                    snprintf(cmd_buf, sizeof(cmd_buf),
                             "%s agent_new.c", DELETE_CMD);
                    system(cmd_buf);

                    printf("[Watchdog] 暫存檔已清理，Watchdog 結束。\n");
                    break;
                } else {
                    printf("[Watchdog] 新版本執行失敗 (Exit %d)！"
                           "觸發回退機制...\n", new_status);

                    char cmd_buf[256];
                    snprintf(cmd_buf, sizeof(cmd_buf),
                             "%s %s", DELETE_CMD, NEW_EXECUTABLE_NAME);
                    system(cmd_buf);
                    snprintf(cmd_buf, sizeof(cmd_buf),
                             "%s agent_new.c", DELETE_CMD);
                    system(cmd_buf);

                    printf("[Watchdog] 已捨棄新版本，"
                           "等待 3 秒後重啟 Worker...\n");
                    SLEEP_MS(3000);
                }
            } else {
                printf("[Watchdog] 未發現新版本執行檔，"
                       "重新啟動 Worker...\n");
            }
        } else {
            printf("[Watchdog] 警告：Agent 崩潰或失敗 (Exit != 0)！\n");
            printf("[Watchdog] 啟動 Rollback 機制，捨棄新代碼...\n");

            char cmd_buf[256];
            snprintf(cmd_buf, sizeof(cmd_buf),
                     "%s %s", DELETE_CMD, NEW_EXECUTABLE_NAME);
            system(cmd_buf);
            snprintf(cmd_buf, sizeof(cmd_buf),
                     "%s agent_new.c", DELETE_CMD);
            system(cmd_buf);

            printf("[Watchdog] 等待 3 秒後重啟穩定版本...\n");
            SLEEP_MS(3000);
        }
    }
}

// ====================================================================
//                          主程式入口
// ====================================================================

int main(int argc, char *argv[]) {
    init_console_encoding();

    if (argc > 1 && strcmp(argv[1], "--worker") == 0) {
        run_agent_worker();
    } else {
        run_watchdog();
    }
    return 0;
}
