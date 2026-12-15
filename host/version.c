/* version.dll: the file-version queries over a lifted module's PE resource.
 *
 * The host's file system is virtual, but every module it maps carries its
 * original RT_VERSION resource. Batman: Arkham Asylum reads PhysXCore.dll's
 * FileVersion this way before creating the PhysX SDK (it requires at least
 * 2.8.1.21), so the check needs a real VS_FIXEDFILEINFO, not a trap.
 *
 * GetFileVersionInfoSizeW/GetFileVersionInfoW serve the resource of the module
 * whose file name matches lpFileName; VerQueryValueW parses the copied
 * VS_VERSIONINFO block for "\", "\VarFileInfo\Translation" and
 * "\StringFileInfo\<langcodepage>\<name>". */
#include "host.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

enum { VERSION_RT_VERSION = 16, VERSION_VS_VERSION_INFO = 1, VERSION_NOT_FOUND = 1812 };

typedef struct {
    uint32_t at, end, value_at, value_bytes, children;
    uint16_t type, value_length;
} version_node;

static uint32_t version_align(uint32_t value) { return (value + 3u) & ~3u; }

static uint32_t version_key_chars(uint32_t at, uint32_t stop)
{
    for (uint32_t i = 0; at + 2u * i + 2 <= stop; ++i) {
        if (!void_vm_readable(at + 2u * i, 2)) return 0xFFFFFFFFu;
        if (!MEM16(at + 2u * i)) return i;
        if (i > 127) return 0xFFFFFFFFu;
    }
    return 0xFFFFFFFFu;
}

static int version_key_is(uint32_t at, uint32_t chars, const char *name)
{
    size_t length = strlen(name);
    if (chars != length) return 0;
    for (size_t i = 0; i < length; ++i) {
        uint16_t c = MEM16(at + 2u * (uint32_t)i);
        if (c > 0x7F || tolower((int)c) != tolower((unsigned char)name[i])) return 0;
    }
    return 1;
}

/* A VS_VERSIONINFO node: wLength, wValueLength, wType, szKey (UTF-16), padding,
 * the value, padding and the child nodes. */
static int version_node_open(uint32_t at, uint32_t stop, version_node *node)
{
    if (!at || at + 6 > stop || !void_vm_readable(at, 6)) return 0;
    uint32_t length = MEM16(at);
    if (length < 6 || at + length > stop) return 0;
    node->at = at;
    node->end = at + length;
    node->value_length = MEM16(at + 2);
    node->type = MEM16(at + 4);
    uint32_t chars = version_key_chars(at + 6, at + length);
    if (chars == 0xFFFFFFFFu) return 0;
    node->value_at = version_align(at + 6 + 2u * (chars + 1));
    node->value_bytes = node->type == 1 ? 2u * (uint32_t)node->value_length : node->value_length;
    if (node->value_at + node->value_bytes > node->end) return 0;
    node->children = version_align(node->value_at + node->value_bytes);
    return 1;
}

static int version_child(uint32_t at, uint32_t stop, const char *name, version_node *child)
{
    while (at + 6 <= stop) {
        version_node node;
        if (!version_node_open(at, stop, &node)) return 0;
        uint32_t chars = version_key_chars(node.at + 6, node.end);
        if (chars != 0xFFFFFFFFu && version_key_is(node.at + 6, chars, name)) { *child = node; return 1; }
        at = version_align(node.end);
    }
    return 0;
}

static int version_root(uint32_t block, version_node *root)
{
    if (!block || !void_vm_readable(block, 6)) return 0;
    uint32_t length = MEM16(block);
    if (length < 6) return 0;
    return version_node_open(block, block + length, root);
}

static uint32_t version_blob(uint32_t path_va, int wide, uint32_t *size)
{
    char *path = wide ? void_wstr_utf8(path_va) : void_astr_utf8(path_va);
    if (!path) return 0;
    uint32_t base = void_module_handle(path);
    free(path);
    if (!base) return 0;
    return void_resource_find(base, VERSION_RT_VERSION, VERSION_VS_VERSION_INFO, size);
}

static uint32_t version_size(uint32_t path_va, int wide, uint32_t handle_out)
{
    uint32_t size = 0;
    uint32_t data = version_blob(path_va, wide, &size);
    if (handle_out && void_vm_writable(handle_out, 4)) MEM32(handle_out) = 0;
    if (!data) { void_set_last_error(VERSION_NOT_FOUND); return 0; }
    return size;
}

static uint32_t version_info(uint32_t path_va, int wide, uint32_t max, uint32_t out)
{
    uint32_t size = 0;
    uint32_t data = version_blob(path_va, wide, &size);
    if (!data) { void_set_last_error(VERSION_NOT_FOUND); return 0; }
    uint32_t length = size < max ? size : max;
    if (!out || !length || !void_vm_writable(out, length)) return 0;
    memcpy(RECOMP_GUEST_PTR(out), RECOMP_GUEST_PTR(data), length);
    return 1;
}

static uint32_t version_query(uint32_t block, uint32_t subblock_va, int wide, uint32_t out, uint32_t length_out)
{
    char *sub = wide ? void_wstr_utf8(subblock_va) : void_astr_utf8(subblock_va);
    if (!sub) return 0;
    uint32_t result = 0;
    if (out && length_out && void_vm_writable(out, 4) && void_vm_writable(length_out, 4)) {
        MEM32(out) = 0;
        MEM32(length_out) = 0;
        version_node root;
        if (version_root(block, &root)) {
            if (!strcmp(sub, "\\")) {
                /* VS_FIXEDFILEINFO: the root's value. */
                if (root.value_at && root.value_bytes) {
                    MEM32(out) = root.value_at;
                    MEM32(length_out) = root.value_bytes;
                    result = 1;
                }
            } else if (!strncasecmp(sub, "\\VarFileInfo\\", 13)) {
                version_node info, value;
                if (version_child(root.at, root.end, "VarFileInfo", &info) &&
                    version_child(info.at, info.end, sub + 13, &value) && value.value_at) {
                    MEM32(out) = value.value_at;
                    MEM32(length_out) = value.value_bytes;
                    result = 1;
                }
            } else if (!strncasecmp(sub, "\\StringFileInfo\\", 16)) {
                const char *table = sub + 16, *key = strchr(table, '\\');
                version_node info, block_table, value;
                if (key && key - table == 8 &&
                    version_child(root.at, root.end, "StringFileInfo", &info) &&
                    version_child(info.at, info.end, table, &block_table) &&
                    version_child(block_table.at, block_table.end, key + 1, &value) && value.value_at) {
                    MEM32(out) = value.value_at;
                    /* A string's length is reported in characters. */
                    MEM32(length_out) = value.type == 1 ? value.value_length : value.value_bytes;
                    result = 1;
                }
            }
        }
    }
    free(sub);
    return result;
}

WINAPI_EXPORT("version.dll", GetFileVersionInfoSizeW, 2) { return version_size(ARG(0), 1, ARG(1)); }
WINAPI_EXPORT("version.dll", GetFileVersionInfoSizeA, 2) { return version_size(ARG(0), 0, ARG(1)); }
WINAPI_EXPORT("version.dll", GetFileVersionInfoW, 4) { return version_info(ARG(0), 1, ARG(2), ARG(3)); }
WINAPI_EXPORT("version.dll", GetFileVersionInfoA, 4) { return version_info(ARG(0), 0, ARG(2), ARG(3)); }
WINAPI_EXPORT("version.dll", VerQueryValueW, 4) { return version_query(ARG(0), ARG(1), 1, ARG(2), ARG(3)); }
WINAPI_EXPORT("version.dll", VerQueryValueA, 4) { return version_query(ARG(0), ARG(1), 0, ARG(2), ARG(3)); }
