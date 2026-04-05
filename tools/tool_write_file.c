#include "../tool_interface.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cjson/cJSON.h>

static ToolResult execute(const char *params_json) {
    ToolResult r = {1, NULL};

    cJSON *params = cJSON_Parse(params_json);
    if (!params) {
        r.output = strdup("[Error] Invalid JSON params");
        return r;
    }

    cJSON *path_item    = cJSON_GetObjectItemCaseSensitive(params, "path");
    cJSON *content_item = cJSON_GetObjectItemCaseSensitive(params, "content");

    if (!cJSON_IsString(path_item) || !cJSON_IsString(content_item)) {
        r.output = strdup("[Error] Missing 'path' or 'content' parameter");
        cJSON_Delete(params);
        return r;
    }

    FILE *f = fopen(path_item->valuestring, "w");
    if (!f) {
        char buf[512];
        snprintf(buf, sizeof(buf), "[Error] Cannot open file for writing: %s",
                 path_item->valuestring);
        r.output = strdup(buf);
        cJSON_Delete(params);
        return r;
    }

    fputs(content_item->valuestring, f);
    fclose(f);

    char buf[512];
    snprintf(buf, sizeof(buf), "Successfully wrote %zu bytes to %s",
             strlen(content_item->valuestring), path_item->valuestring);
    r.success = 0;
    r.output = strdup(buf);
    cJSON_Delete(params);
    return r;
}

ToolDefinition tool_write_file = {
    .name = "write_file",
    .description = "寫入內容到指定檔案",
    .params_schema = "{\"type\":\"object\",\"properties\":"
                     "{\"path\":{\"type\":\"string\",\"description\":\"檔案路徑\"},"
                     "\"content\":{\"type\":\"string\",\"description\":\"要寫入的內容\"}},"
                     "\"required\":[\"path\",\"content\"]}",
    .execute = execute
};
