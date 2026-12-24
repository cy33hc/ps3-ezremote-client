#ifndef COMMON_H
#define COMMON_H

#include <string>
#include <vector>
#include <algorithm>
#include <string.h>
#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>

#if defined(DEBUG)
#include <dbglogger.h>
#define LOG dbglogger_log
#else
#define LOG(...)
#endif

#define HTTP_SUCCESS(x) (x >= 200 && x < 300)
#define MIN(a,b) (((a)<(b))?(a):(b))
#define MAX(a,b) (((a)>(b))?(a):(b))

typedef struct
{
    uint32_t year;
    uint32_t month;
    uint32_t day;
    uint32_t dayOfWeek;
    uint32_t hours;
    uint32_t minutes;
    uint32_t seconds;
    uint32_t microsecond;
} DateTime;

struct DirEntry
{
    std::string directory;
    std::string name;
    char display_size[48] = {0};
    char display_date[48] = {0};
    // Unix-style permission string (e.g. "rwxr-xr-x"), derived from stat mode.
    // Used by the web UI file listing / properties dialog.
    char rights[12] = {0};
    std::string path;
    uint64_t file_size = 0;
    bool isDir = false;
    bool isLink = false;
    DateTime modified = {0};
    bool selectable = false;

    friend bool operator<(DirEntry const &a, DirEntry const &b)
    {
        return a.name < b.name;
    }

    static bool DirEntryLess(const DirEntry &a, const DirEntry &b)
    {
        bool aIsParent = strcasecmp(a.name.c_str(), "..") == 0;
        bool bIsParent = strcasecmp(b.name.c_str(), "..") == 0;
        if (aIsParent && !bIsParent)
            return true;
        if (!aIsParent && bIsParent)
            return false;

        if (a.isDir && !b.isDir)
        {
            return true;
        }
        else if (!a.isDir && b.isDir)
        {
            return false;
        }

        return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
    }

    static void Sort(std::vector<DirEntry> &list)
    {
        std::sort(list.begin(), list.end(), DirEntryLess);
    }

    static void SetDisplaySize(DirEntry *entry)
    {
        if (entry->file_size < 1024)
        {
            sprintf(entry->display_size, "%ldB", entry->file_size);
        }
        else if (entry->file_size < 1024 * 1024)
        {
            sprintf(entry->display_size, "%.2fKB", entry->file_size * 1.0f / 1024);
        }
        else if (entry->file_size < 1024 * 1024 * 1024)
        {
            sprintf(entry->display_size, "%.2fMB", entry->file_size * 1.0f / (1024 * 1024));
        }
        else
        {
            sprintf(entry->display_size, "%.2fGB", entry->file_size * 1.0f / (1024 * 1024 * 1024));
        }
    }
};

static lxb_dom_node_t *NextChildElement(lxb_dom_element_t *element)
{
    lxb_dom_node_t *node = element->node.first_child;
    while (node != nullptr && node->type != LXB_DOM_NODE_TYPE_ELEMENT)
    {
        node = node->next;
    }
    return node;
}

static lxb_dom_node_t *NextElement(lxb_dom_node_t *node)
{
    lxb_dom_node_t *next = node->next;
    while (next != nullptr && next->type != LXB_DOM_NODE_TYPE_ELEMENT)
    {
        next = next->next;
    }
    return next;
}

static lxb_dom_node_t *NextChildTextNode(lxb_dom_element_t *element)
{
    lxb_dom_node_t *node = element->node.first_child;
    while (node != nullptr && node->type != LXB_DOM_NODE_TYPE_TEXT)
    {
        node = node->next;
    }
    return node;
}

static lxb_dom_node_t *NextTextNode(lxb_dom_node_t *node)
{
    lxb_dom_node_t *next = node->next;
    while (next != nullptr && next->type != LXB_DOM_NODE_TYPE_TEXT)
    {
        next = next->next;
    }
    return next;
}

#endif