/**
 ******************************************************************************
 * @file    mem_slab.h
 * @author  Application Team
 * @brief   HAL memory pool with slab allocator header file
 ******************************************************************************
 * @attention
 *
 * Copyright (c) 2023 STMicroelectronics.
 * All rights reserved.
 *
 * This software is licensed under terms that can be found in the LICENSE file
 * in the root directory of this software component.
 * If no LICENSE file comes with this software, it is provided AS-IS.
 *
 ******************************************************************************
 */

#ifndef __MEM_SLAB_H
#define __MEM_SLAB_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Configuration parameters */
#define MEM_INTERNAL_SIZE   (512 * 1024)        /* 512KB internal pool */
#if defined(BOARD_PSRAM_SIZE) && BOARD_PSRAM_SIZE == 64
/* External PSRAM pool: keep below APP_EXT (56MB) to leave room for other IN_PSRAM data */
#define MEM_EXTERNAL_SIZE   (52 * 1024 * 1024)  /* 52MB external pool */
#define MEM_VIDEO_SIZE      0                   /* 64MB board shares MEM_LARGE */
#else
/* 32MB PSRAM (28MB linker region, 24 MiB total dynamic slab budget):
 * Isolate large contiguous video buffers (PIPE1 + H.264 VENC EWL) in a
 * dedicated slab pool so dynamic stream resolution switches never fragment
 * against Web/NN/MQTT allocations.
 * Peak demand on 32MB:
 *   - 1080p: 2x 1080p RGB565 (7.91 MiB) + 1080p VENC (4.48 MiB) = 12.39 MiB
 *   - pipe2: 1x 4MP on-demand snapshot (7.79 MiB) + PIPE2 VENC  = ~8.00 MiB (0 B idle)
 *   - 720p : 3x 720p RGB565 (5.27 MiB) + 720p VENC (2.01 MiB)   =  7.28 MiB
 * Combined with trimming PSRAM-resident lwIP MEM_SIZE (1M->384K), FreeRTOS
 * txfr_byte_pool (256K->128K), WS_FIFO_SLOTS (5->3), and reclaiming unused
 * PSRAM linker slack, MEM_LARGE grows to 12.75 MiB (25.5 MiB total slab). */
#define MEM_VIDEO_SIZE      ((12 * 1024 + 768) * 1024)  /* 12.75 MiB dedicated video pool */
#define MEM_EXTERNAL_SIZE   ((12 * 1024 + 768) * 1024)  /* 12.75 MiB general external pool */
#endif
#define MEM_SLAB_SMALL_THRESHOLD    4096    /* Small allocation threshold */

/* Memory allocation preferences */
typedef enum {
    MEM_FAST = 0,       /* Prefer fast internal RAM */
    MEM_LARGE,          /* Prefer large external PSRAM */
    MEM_ANY,            /* Any available memory */
    MEM_VIDEO           /* Dedicated video DMA pool (PIPE1 + VENC); aliases MEM_LARGE when MEM_VIDEO_SIZE == 0 */
} mem_type_t;

/* Error codes */
#define MEM_OK              0
#define MEM_ERROR          -1
#define MEM_NO_MEMORY      -2
#define MEM_INVALID_PARAM  -3

/* Core API Functions */

/**
 * @brief Initialize HAL memory pool system
 * @param internal_base Base address for internal RAM pool (NULL for auto)
 * @param external_base Base address for external PSRAM pool (NULL for auto)
 * @return MEM_OK on success, error code otherwise
 */
int32_t hal_mem_init(void *internal_base, void *external_base);

/**
 * @brief Deinitialize HAL memory pool system
 */
void hal_mem_deinit(void);

/**
 * @brief Allocate memory with preference
 * @param size Size to allocate
 * @param type Memory type preference
 * @return Pointer to allocated memory, NULL on failure
 */
void *hal_mem_alloc(size_t size, mem_type_t type);

/**
 * @brief Allocate zero-initialized memory
 * @param nmemb Number of elements
 * @param size Size of each element
 * @param type Memory type preference
 * @return Pointer to allocated memory, NULL on failure
 */
void *hal_mem_calloc(size_t nmemb, size_t size, mem_type_t type);

/**
 * @brief Allocate aligned memory
 * @param size Size to allocate
 * @param alignment Alignment
 * @param type Memory type preference
 * @return Pointer to allocated memory, NULL on failure
 */
void *hal_mem_alloc_aligned(size_t size, uint32_t alignment, mem_type_t type);
/**
 * @brief Free memory (auto-detects pool)
 * @param ptr Pointer to memory to free
 */
void hal_mem_free(void *ptr);


void *hal_mem_realloc(void *ptr, size_t size, mem_type_t type);

/* Statistics and Information */

/**
 * @brief Get memory information
 * @param total_size Total size of the memory pool
 * @param used_size Used size of the memory pool
 * @param type Memory type preference
 * @return MEM_OK on success, error code otherwise
 */
int32_t hal_mem_get_info(uint32_t *total_size, uint32_t *used_size, mem_type_t type);

/**
 * @brief Get memory usage statistics
 * @return MEM_OK on success, error code otherwise
 */
int32_t hal_mem_get_stats(void);

/**
 * @brief Check if pointer is from internal RAM pool
 * @param ptr Pointer to check
 * @return true if from internal pool, false otherwise
 */
bool hal_mem_is_internal(void *ptr);

/**
 * @brief Check if pointer is from external PSRAM pool
 * @param ptr Pointer to check
 * @return true if from external pool, false otherwise
 */
bool hal_mem_is_external(void *ptr);

/**
 * @brief Check if pointer is from dedicated video PSRAM pool
 * @param ptr Pointer to check
 * @return true if from video pool, false otherwise
 */
bool hal_mem_is_video(void *ptr);

/* Convenience macros for common allocations */
/**
 * @brief Allocate fast memory (internal RAM)
 * @param size Size to allocate
 * @return Pointer to allocated memory, NULL on failure
 */
#define hal_mem_alloc_fast(size) \
    hal_mem_alloc((size), MEM_FAST)

/**
 * @brief Allocate large memory (external PSRAM)
 * @param size Size to allocate
 * @return Pointer to allocated memory, NULL on failure
 */
#define hal_mem_alloc_large(size) \
    hal_mem_alloc((size), MEM_LARGE)


#define hal_mem_realloc_large(ptr, size) \
    hal_mem_realloc(ptr, size, MEM_LARGE)

/**
 * @brief Allocate any available memory
 * @param size Size to allocate
 * @return Pointer to allocated memory, NULL on failure
 */
#define hal_mem_alloc_any(size) \
    hal_mem_alloc((size), MEM_ANY)

/**
 * @brief Allocate fast zero-initialized memory
 * @param nmemb Number of elements
 * @param size Size of each element
 * @return Pointer to allocated memory, NULL on failure
 */
#define hal_mem_calloc_fast(nmemb, size) \
    hal_mem_calloc((nmemb), (size), MEM_FAST)

/**
 * @brief Allocate large zero-initialized memory
 * @param nmemb Number of elements
 * @param size Size of each element
 * @return Pointer to allocated memory, NULL on failure
 */
#define hal_mem_calloc_large(nmemb, size) \
    hal_mem_calloc((nmemb), (size), MEM_LARGE)

/**
 * @brief Allocate dedicated video DMA memory (PIPE1 / VENC)
 * @param size Size to allocate
 * @return Pointer to allocated memory, NULL on failure
 */
#define hal_mem_alloc_video(size) \
    hal_mem_alloc((size), MEM_VIDEO)

/* Module registration functions */

/**
 * @brief Register memory module with device manager
 */
void hal_mem_register(void);

/**
 * @brief Unregister memory module from device manager
 */
void hal_mem_unregister(void);

#ifdef __cplusplus
}
#endif

#endif /* __MEM_SLAB_H */
