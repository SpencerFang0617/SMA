#include "../tool_interface.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cjson/cJSON.h>

#define READ_FILE_MAX_SIZE (64 * 1024)

static ToolResult execute(const char *params_json) {
    ToolResult r = {1, NULL};

    cJSON *params = cJSON_Parse(params_json);
    if (!params) {
        r.output = strdup("[Error] Invalid JSON params");
        return r;
    }

    cJSON *path_item = cJSON_GetObjectItemCaseSensitive(params, "path");
    if (!cJSON_IsString(path_item)) {
        r.output = strdup("[Error] Missing 'path' parameter");
        cJSON_Delete(params);
        return r;
    }

    FILE *f = fopen(path_item->valuestring, "rb");
    if (!f) {
        char buf[512];
        snprintf(buf, sizeof(buf), "[Error] Cannot open file: %s", path_item->valuestring);
        r.output = strdup(buf);
        cJSON_Delete(params);
        return r;
    }

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (len > READ_FILE_MAX_SIZE) {
        r.output = strdup("[Error] File too large (>64KB)");
        fclose(f);
        cJSON_Delete(params);
        return r;
    }

    char *content = (char *)malloc((size_t)len + 1);
    if (!content) {
        r.output = strdup("[Error] Memory allocation failed");
        fclose(f);
        cJSON_Delete(params);
        return r;
    }

    fread(content, 1, (size_t)len, f);
    content[len] = '\0';
    fclose(f);

    r.success = 0;
    r.output = content;
    cJSON_Delete(params);
    return r;
}

ToolDefinition tool_read_file = {
    .name = "read_file",
    .description = "讀取指定路徑的檔案內容",
    .params_schema = "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"檔案路徑\"}},\"required\":[\"path\"]}",
    .execute = execute
};
