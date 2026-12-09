/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/* The WLFW client (TASK-004) with the kernel's allocator; the client source takes its allocator from the includer. */
#include <kern/kalloc.h>
#include <sys/errno.h>
#define MI8_ALLOC(n)    kalloc_data((n), Z_WAITOK | Z_ZERO)
#define MI8_FREE(p, n)  kfree_data((p), (n))
#include "mi8_wlfw.c"
