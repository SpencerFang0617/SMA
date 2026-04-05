#ifndef TOOL_INTERFACE_H
#define TOOL_INTERFACE_H

#include <stddef.h>

typedef struct {
    int success;       /* 0 = 成功, 非 0 = 失敗 */
    char *output;      /* 工具輸出文字 (caller 需 free) */
} ToolResult;

typedef struct {
    const char *name;
    const char *description;
    const char *params_schema;   /* JSON Schema 字串 */
    ToolResult (*execute)(const char *params_json);
} ToolDefinition;

#endif /* TOOL_INTERFACE_H */
