/**
 * cmd_gate.c — 命令准入闸门（见 cmd_gate.h）
 */
#include "cmd_gate.h"

#include <string.h>

typedef struct {
    char     id[CMD_GATE_ID_MAX];
    uint64_t generation;
    bool     used;
} gate_slot_t;

static gate_slot_t s_ring[CMD_GATE_WINDOW];
static uint8_t     s_next;   /* 环形写指针 */
static uint8_t     s_count;
static uint64_t    s_floor;

static bool id_valid(const char *id)
{
    if (id == NULL) {
        return false;
    }
    const size_t n = strlen(id);
    return n > 0 && n < CMD_GATE_ID_MAX;
}

void cmd_gate_reset(void)
{
    memset(s_ring, 0, sizeof(s_ring));
    s_next = 0;
    s_count = 0;
    s_floor = 0;
}

bool cmd_gate_seen(const char *command_id)
{
    if (!id_valid(command_id)) {
        return false;
    }
    for (size_t i = 0; i < CMD_GATE_WINDOW; i++) {
        if (s_ring[i].used && strcmp(s_ring[i].id, command_id) == 0) {
            return true;
        }
    }
    return false;
}

cmd_gate_result_t cmd_gate_admit(uint64_t generation, const char *command_id)
{
    if (!id_valid(command_id)) {
        return CMD_GATE_INVALID;
    }

    if (cmd_gate_seen(command_id)) {
        return CMD_GATE_DUP;
    }

    /* 严格小于才算回退：同 generation 的不同命令（一批里多条）必须都能执行 */
    if (generation < s_floor) {
        return CMD_GATE_STALE;
    }

    gate_slot_t *slot = &s_ring[s_next];
    memcpy(slot->id, command_id, strlen(command_id) + 1);
    slot->generation = generation;
    slot->used = true;

    s_next = (uint8_t)((s_next + 1U) % CMD_GATE_WINDOW);
    if (s_count < CMD_GATE_WINDOW) {
        s_count++;
    }
    if (generation > s_floor) {
        s_floor = generation;
    }
    return CMD_GATE_ACCEPT;
}

void cmd_gate_forget(const char *command_id)
{
    if (!id_valid(command_id)) {
        return;
    }
    for (size_t i = 0; i < CMD_GATE_WINDOW; i++) {
        if (s_ring[i].used && strcmp(s_ring[i].id, command_id) == 0) {
            s_ring[i].used = false;
            s_ring[i].id[0] = '\0';
            if (s_count > 0) {
                s_count--;
            }
            return;
        }
    }
}

uint64_t cmd_gate_floor(void)
{
    return s_floor;
}

uint8_t cmd_gate_window_count(void)
{
    return s_count;
}
