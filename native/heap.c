/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include <string.h>

typedef struct HeapBlock {
    size_t size;
    struct HeapBlock *next;
    bool available;
} HeapBlock;

#define ALIGNMENT 16u
#define HEADER_SIZE ((sizeof(HeapBlock) + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1))

static HeapBlock *first;

bool bare_heap_init(BareSpan memory)
{
    if (!memory.base || memory.base > UINTPTR_MAX || (memory.base & (ALIGNMENT - 1)) ||
        memory.size > UINTPTR_MAX - memory.base || memory.size < HEADER_SIZE + ALIGNMENT)
        return false;
    first = (void *)(uintptr_t)memory.base;
    *first = (HeapBlock){
        .size = ((size_t)memory.size & ~(size_t)(ALIGNMENT - 1)) - HEADER_SIZE,
        .available = true,
    };
    return true;
}

void *wyse_pool_alloc(size_t size)
{
    if (size > SIZE_MAX - (ALIGNMENT - 1))
        return NULL;
    size = (size + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1);
    if (size == 0)
        size = ALIGNMENT;
    for (HeapBlock *block = first; block; block = block->next) {
        if (!block->available || block->size < size)
            continue;
        uint8_t *storage = (uint8_t *)block + HEADER_SIZE;
        if (block->size - size >= HEADER_SIZE + ALIGNMENT) {
            HeapBlock *remaining = (void *)(storage + size);
            *remaining = (HeapBlock){
                .size = block->size - size - HEADER_SIZE,
                .next = block->next,
                .available = true,
            };
            block->next = remaining;
            block->size = size;
        }
        block->available = false;
        return storage;
    }
    return NULL;
}

void wyse_pool_free(void *address)
{
    if (!address || !first)
        return;
    HeapBlock *found = NULL;
    for (HeapBlock *block = first; block; block = block->next) {
        if ((uint8_t *)block + HEADER_SIZE == (uint8_t *)address) {
            if (block->available)
                return; /* Ignore double-free cleanly */
            found = block;
            break;
        }
    }
    if (!found)
        return; /* Ignore forged/out-of-heap pointer without corrupting memory */
    found->available = true;
    for (HeapBlock *block = first; block && block->next;) {
        if (block->available && block->next->available) {
            block->size += HEADER_SIZE + block->next->size;
            block->next = block->next->next;
        } else {
            block = block->next;
        }
    }
}

void *pcmalloc(long size)
{
    void *storage = size > 0 ? wyse_pool_alloc((size_t)size) : NULL;
    if (storage)
        memset(storage, 0, (size_t)size);
    return storage;
}
