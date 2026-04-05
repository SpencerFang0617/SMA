#include "../tool_interface.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cjson/cJSON.h>

#if defined(_WIN32) || defined(__MSYS__) || defined(__CYGWIN__)
    #include <windows.h>
#else
    #include <dirent.h>
#endif

#define LIST_DIR_BUF_SIZE (16 * 1024)

static ToolResult execute(const char *params_json) {
    ToolResult r = {1, NULL};

    cJSON *params = cJSON_Parse(params_json);
    if (!params) {
        r.output = strdup("[Error] Invalid JSON params");
        return r;
    }

    cJSON *path_item = cJSON_GetObjectItemCaseSensitive(params, "path");
    const char *dir_path = cJSON_IsString(path_item) ? path_item->valuestring : ".";

    char *buffer = (char *)malloc(LIST_DIR_BUF_SIZE);
    if (!buffer) {
        r.output = strdup("[Error] Memory allocation failed");
        cJSON_Delete(params);
        return r;
    }
    buffer[0] = '\0';
    size_t buf_len = 0;

#if defined(_WIN32) || defined(__MSYS__) || defined(__CYGWIN__)
    char search_path[512];
    snprintf(search_path, sizeof(search_path), "%s\\*", dir_path);

    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(search_path, &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        snprintf(buffer, LIST_DIR_BUF_SIZE, "[Error] Cannot open directory: %s", dir_path);
        r.output = buffer;
        cJSON_Delete(params);
        return r;
    }
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
            continue;
        const char *type_tag = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                                   ? "[DIR]" : "[FILE]";
        size_t needed = strlen(fd.cFileName) + 16;
        if (buf_len + needed < LIST_DIR_BUF_SIZE) {
            buf_len += (size_t)snprintf(buffer + buf_len,
                                        LIST_DIR_BUF_SIZE - buf_len,
                                        "%s %s\n", type_tag, fd.cFileName);
        }
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
#else
    DIR *d = opendir(dir_path);
    if (!d) {
        snprintf(buffer, LIST_DIR_BUF_SIZE, "[Error] Cannot open directory: %s", dir_path);
        r.output = buffer;
        cJSON_Delete(params);
        return r;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        const char *type_tag = (ent->d_type == DT_DIR) ? "[DIR]" : "[FILE]";
        size_t needed = strlen(ent->d_name) + 16;
        if (buf_len + needed < LIST_DIR_BUF_SIZE) {
            buf_len += (size_t)snprintf(buffer + buf_len,
                                        LIST_DIR_BUF_SIZE - buf_len,
                                        "%s %s\n", type_tag, ent->d_name);
        }
    }
    closedir(d);
#endif

    r.success = 0;
    r.output = buffer;
    cJSON_Delete(params);
    return r;
}

ToolDefinition tool_list_dir = {
    .name = "list_dir",
    .description = "列出指定目錄的檔案與子目錄",
    .params_schema = "{\"type\":\"object\",\"properties\":"
                     "{\"path\":{\"type\":\"string\",\"description\":\"目錄路徑，預設為當前目錄\"}}}",
    .execute = execute
};
