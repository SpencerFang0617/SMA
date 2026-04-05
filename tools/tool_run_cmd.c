#include "../tool_interface.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cjson/cJSON.h>

#if defined(_MSC_VER)
    #define popen  _popen
    #define pclose _pclose
#endif

#define RUN_CMD_BUF_SIZE (32 * 1024)

static ToolResult execute(const char *params_json) {
    ToolResult r = {1, NULL};

    cJSON *params = cJSON_Parse(params_json);
    if (!params) {
        r.output = strdup("[Error] Invalid JSON params");
        return r;
    }

    cJSON *cmd_item = cJSON_GetObjectItemCaseSensitive(params, "command");
    if (!cJSON_IsString(cmd_item)) {
        r.output = strdup("[Error] Missing 'command' parameter");
        cJSON_Delete(params);
        return r;
    }

    size_t cmd_len = strlen(cmd_item->valuestring);
    char *full_cmd = (char *)malloc(cmd_len + 16);
    if (!full_cmd) {
        r.output = strdup("[Error] Memory allocation failed");
        cJSON_Delete(params);
        return r;
    }
    snprintf(full_cmd, cmd_len + 16, "%s 2>&1", cmd_item->valuestring);

    FILE *fp = popen(full_cmd, "r");
    free(full_cmd);
    if (!fp) {
        r.output = strdup("[Error] Failed to execute command");
        cJSON_Delete(params);
        return r;
    }

    char *buffer = (char *)malloc(RUN_CMD_BUF_SIZE);
    if (!buffer) {
        pclose(fp);
        r.output = strdup("[Error] Memory allocation failed");
        cJSON_Delete(params);
        return r;
    }
    buffer[0] = '\0';
    size_t buf_len = 0;

    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t llen = strlen(line);
        if (buf_len + llen < RUN_CMD_BUF_SIZE - 1) {
            memcpy(buffer + buf_len, line, llen);
            buf_len += llen;
            buffer[buf_len] = '\0';
        }
    }

    int status = pclose(fp);

    if (buf_len + 64 < RUN_CMD_BUF_SIZE) {
        buf_len += (size_t)snprintf(buffer + buf_len, RUN_CMD_BUF_SIZE - buf_len,
                                    "\n[Exit code: %d]", status);
    }

    r.success = (status == 0) ? 0 : 1;
    r.output  = buffer;
    cJSON_Delete(params);
    return r;
}

ToolDefinition tool_run_cmd = {
    .name = "run_cmd",
    .description = "執行 shell 指令並回傳輸出結果",
    .params_schema = "{\"type\":\"object\",\"properties\":"
                     "{\"command\":{\"type\":\"string\",\"description\":\"要執行的指令\"}},"
                     "\"required\":[\"command\"]}",
    .execute = execute
};
