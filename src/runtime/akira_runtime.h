/**
 * @file akira_runtime.h
 * @brief AkiraOS Runtime - WASM Micro Runtime Integration
 *
 * Provides a simplified interface to the WASM Micro Runtime (WAMR).
 * @stability stable
 * @since 1.3
 */

#ifndef AKIRA_RUNTIME_H
#define AKIRA_RUNTIME_H

/* Minimal public header for the unified Akira runtime.
 * Per Minimalist Architecture this header only includes Zephyr basics and
 * the WAMR export header (no heavy dependencies here).
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

/* Optional WAMR dependency - provide minimal typedefs if runtime is disabled */
#ifdef CONFIG_AKIRA_WASM_RUNTIME
#include <wasm_export.h>
#else
typedef void *wasm_exec_env_t;
typedef void *wasm_module_inst_t;
#endif

#include <stdint.h>
#include <stdbool.h>
#include "manifest_parser.h"
#include <runtime/security/sandbox.h>
#include <runtime/runtime_cache.h>
#include <runtime/security/trust_levels.h>
#include <akira_app_containment.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef AKIRA_MAX_WASM_INSTANCES
#ifdef CONFIG_MAX_CONTAINERS
#define AKIRA_MAX_WASM_INSTANCES CONFIG_MAX_CONTAINERS
#else
#define AKIRA_MAX_WASM_INSTANCES 8
#endif
#endif

/**
 * @brief WASM app lifecycle status
 *
 * CREATED  → RUNNING (thread spawned, sem_start posted)
 * RUNNING  → EXITED  (thread returned from wasm_runtime_call_wasm)
 * EXITED   → STOPPED (k_thread_join() completed, resources freed)
 * Any      → ERROR   (instantiation failed, exception, or terminate timeout)
 */
typedef enum {
    AKIRA_APP_STATUS_CREATED = 0, /**< Loaded, not yet started */
    AKIRA_APP_STATUS_RUNNING = 1, /**< Thread is executing WASM */
    AKIRA_APP_STATUS_EXITED  = 2, /**< WASM returned, thread finishing cleanup */
    AKIRA_APP_STATUS_STOPPED = 3, /**< Thread joined, slot can be reused */
    AKIRA_APP_STATUS_ERROR   = 4, /**< Fatal error during start or execution */
} akira_app_status_t;

/* Internal managed app structure */
typedef struct {
    bool used;
    char name[32];
    wasm_module_t module;
    wasm_module_inst_t instance;
    wasm_exec_env_t exec_env;

    /* Lifecycle: status replaces old bool running */
    uint8_t status;           /**< akira_app_status_t */
    int8_t exit_code;         /**< Last exit code from WASM main() */
    bool stop_requested;      /**< akira_runtime_stop() asked WAMR to unwind this slot */
    bool crashed;             /**< killed by a fault in its own thread (contained) */
    bool parked;              /**< crashed inside a lock-holding native: slot unusable until reboot */
    uint32_t generation;      /**< bumped each time the slot is reserved or started */
    struct k_sem stop_sem;    /**< given on stop: wakes the app's interruptible waits */
    atomic_t native_critical; /**< >0 while a native holds a system lock (never abort) */
    atomic_t wamr_bytes;      /**< WAMR memory allocated on the app's thread (linear memory, instance) */

    /* Thread synchronization */
    k_tid_t tid;              /**< Thread ID (NULL if not running) */
    struct k_sem sem_start;   /**< Posted when WAMR instance is ready */
    struct k_mutex exit_mutex;  /**< Per-slot mutex for cond_exit wait — isolates stop() calls across slots */
    struct k_condvar cond_exit; /**< Broadcast when thread exits */

    uint64_t cap_mask;        /**< capability bitmask from manifest */
    bool attested;            /**< an admission provider trusted its signature */
    uint32_t memory_quota;    /**< memory quota from manifest (0 = unlimited) */
    uint32_t stack_size;      /**< thread stack from manifest "stack_kb" (0 = pre-allocated one) */
    atomic_t memory_used;     /**< current memory usage (bytes) — updated atomically */
    char commands_json[MANIFEST_COMMANDS_JSON_MAX_LEN]; /**< raw "commands" array from manifest */

    /* Security: sandbox context for syscall filtering + rate limiting */
    sandbox_ctx_t sandbox;
    akira_trust_level_t trust_level;

    /* Performance: per-instance execution statistics */
    runtime_perf_stats_t perf;

    /* Cache: SHA-256 hash of loaded binary for module cache */
    uint8_t binary_hash[32];
    bool hash_valid;

    /* WAMR string lifetime: WAMR stores raw pointers into the binary buffer
     * for export/import name strings when wasm_binary_freeable=false (the
     * default). This buffer MUST stay alive until wasm_runtime_unload(). */
    uint8_t *wasm_binary;
} akira_managed_app_t;

/**
 * @brief Callback invoked when a WASM app thread exits
 *
 * Called from the app thread just before it terminates.
 * Safe to call akira_runtime_stop() from within this callback.
 *
 * @param slot      App slot index
 * @param exit_code Return value from WASM main() (0 = success)
 */
typedef void (*akira_runtime_exit_cb_t)(int slot, int exit_code);

/**
 * @brief Register a global exit callback
 *
 * Only one callback is supported. Pass NULL to deregister.
 * Typically called by app_manager during init.
 *
 * @param cb Callback function, or NULL
 */
void akira_runtime_set_exit_callback(akira_runtime_exit_cb_t cb);

/* Initialize the unified runtime (WAMR + storage + native API registration).
 * Returns 0 on success.
 */
int akira_runtime_init(void);

/* Load a WASM binary from memory into the runtime; returns an instance id
 * (>=0) or negative on error.
 */
int akira_runtime_load_wasm(const uint8_t *buffer, uint32_t size);

/* Same as akira_runtime_load_wasm(), but takes ownership of `buffer` instead
 * of copying it: `buffer` must be a standalone akira_malloc_buffer()
 * allocation the caller will not reuse or free. On any outcome — success or
 * failure — this call consumes `buffer`; the caller must not touch it again.
 */
int akira_runtime_load_wasm_owned(uint8_t *buffer, uint32_t size);

/* Size of the xip_apps flash partition (0 if there is none). AOT files built
 * with wamrc --xip are stored in regions of it and run in place. */
size_t akira_runtime_xip_capacity(void);

/* True if an XIP app's region is mapped (only one is at a time); sets its
 * partition offset and size. */
bool akira_runtime_xip_mapped(uint32_t *off, size_t *size);

/* True if `bin` is an AOT file built with wamrc --xip. */
bool akira_runtime_is_xip_aot(const uint8_t *bin, size_t size);

/* Map the XIP AOT file at partition offset `off` (64 KB aligned) so it runs
 * in place. Pass the result to an _owned() load or install call, which
 * unmaps it when the app is destroyed. NULL if there is no such file or
 * another region is mapped. */
uint8_t *akira_runtime_xip_map(uint32_t off, size_t size);

/* Patch an XIP binary's text relocations (firmware addresses) in place, in
 * RAM: the loader cannot patch it once it is in flash. Call before
 * akira_runtime_xip_write(). */
int akira_runtime_xip_patch(uint8_t *bin, size_t size);

/* Erase and write `bin` at partition offset `off`. -EBUSY if that overlaps
 * the mapped region. */
int akira_runtime_xip_write(uint32_t off, const uint8_t *bin, size_t size);

/* Read `size` bytes at partition offset `off` into `buf`. */
int akira_runtime_xip_read(uint32_t off, uint8_t *buf, size_t size);

/* Start/stop a loaded instance by id */
int akira_runtime_start(int instance_id);

/**
 * @brief Copy @p len bytes at @p app_addr of running app @p name's linear
 *        memory to @p out (debugging: shell "akira peek").
 * @return 0, -ENOENT if no such running app, -EFAULT if the range is outside
 *         its memory.
 */
int akira_runtime_peek(const char *name, uint32_t app_addr, void *out, uint32_t len);
int akira_runtime_stop(int instance_id);

/* Persistent installation: save binary and optional manifest to /lfs/apps
 * If manifest_json is NULL, no manifest is saved. Returns instance id or negative on error.
 */
int akira_runtime_install_with_manifest(const char *name, const void *binary, size_t size, const char *manifest_json, size_t manifest_size);

struct akira_admission_record;
/**
 * @brief Load an installed app, checking it against its admission record.
 *
 * @param record  Record written at install (akira_admission.h), or NULL when
 *                there is none. A binary or stored manifest that no longer
 *                matches the record is refused with -EACCES.
 * @return slot id, or negative errno.
 */
int akira_runtime_install_admitted(const char *name, const void *binary, size_t size,
                                   const char *manifest_json, size_t manifest_size,
                                   const struct akira_admission_record *record);
/* Same as akira_runtime_install_admitted(), but takes ownership of `binary`
 * (freed on every outcome) instead of copying it. */
int akira_runtime_install_admitted_owned(const char *name, uint8_t *binary, size_t size,
                                         const char *manifest_json, size_t manifest_size,
                                         const struct akira_admission_record *record);
int akira_runtime_install(const char *name, const void *binary, size_t size);

/* Same as akira_runtime_install_with_manifest(), but takes ownership of
 * `binary` instead of copying it — see akira_runtime_load_wasm_owned(). */
int akira_runtime_install_with_manifest_owned(const char *name, uint8_t *binary, size_t size, const char *manifest_json, size_t manifest_size);

/* Destroy/uninstall helpers */
int akira_runtime_destroy(int instance_id);
int akira_runtime_uninstall(const char *name, int instance_id);

/* Capability guard helpers */
bool akira_security_check_exec(wasm_exec_env_t exec_env, uint64_t capability);
bool akira_security_check_native(uint64_t capability);

/*
 * WASM Memory Allocation with Per-App Quota Enforcement
 *
 * These functions provide quota-aware memory allocation for WASM apps.
 * Use PSRAM-preferred allocation and enforce per-app memory limits.
 * Quota violations return NULL gracefully without crashing.
 */

/**
 * @brief Allocate memory for a WASM app with quota enforcement
 *
 * @param exec_env  WAMR execution environment
 * @param size      Number of bytes to allocate
 * @return Pointer to allocated memory, or NULL on failure/quota exceeded
 */
void *akira_wasm_malloc(wasm_exec_env_t exec_env, size_t size);

/**
 * @brief Free memory allocated with akira_wasm_malloc
 *
 * @param exec_env  WAMR execution environment
 * @param ptr       Pointer to memory
 */
void akira_wasm_free(wasm_exec_env_t exec_env, void *ptr);

/**
 * @brief Get current memory usage for an app
 *
 * @param instance_id  App instance ID
 * @return Current memory usage in bytes
 */
uint32_t akira_runtime_get_memory_used(int instance_id);

/**
 * @brief Get memory quota for an app
 *
 * @param instance_id  App instance ID
 * @return Memory quota in bytes (0 = unlimited)
 */
uint32_t akira_runtime_get_memory_quota(int instance_id);

/**
 * @brief Get the capability mask granted to an app
 *
 * @param instance_id  App instance ID
 * @return Granted AKIRA_CAP_* bitmask, or 0 if the slot is not loaded
 */
uint64_t akira_runtime_get_cap_mask(int instance_id);

/**
 * @brief Get the raw "commands" JSON array from an app's manifest
 *
 * @param instance_id  App instance ID
 * @param buf          Output buffer
 * @param buf_len      Output buffer capacity
 * @return 0 on success, -EINVAL if instance_id is invalid
 */
int akira_runtime_get_commands_json(int instance_id, char *buf, size_t buf_len);

/**
 * @brief Get sandbox context for an app (for API-level syscall checks)
 *
 * @param instance_id  App instance ID
 * @return Pointer to sandbox context, or NULL if invalid
 */
sandbox_ctx_t *akira_runtime_get_sandbox(int instance_id);

/**
 * @brief Get performance statistics for an app
 *
 * @param instance_id  App instance ID
 * @return Pointer to perf stats, or NULL if invalid
 */
runtime_perf_stats_t *akira_runtime_get_perf_stats(int instance_id);

/**
 * @brief Verify WASM binary integrity before loading
 *
 * Performs structural integrity check and optional signature verification.
 * Should be called before akira_runtime_load_wasm() for untrusted binaries.
 *
 * @param binary    WASM binary data
 * @param size      Binary size
 * @param hash_out  Output: SHA-256 hash (32 bytes), can be NULL
 * @return 0 on success, negative on error
 */
int akira_runtime_verify_binary(const uint8_t *binary, uint32_t size,
                                uint8_t *hash_out);

/**
 * @brief Get module cache statistics
 *
 * @param stats  Output statistics struct
 */
void akira_runtime_get_cache_stats(module_cache_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* AKIRA_RUNTIME_H */
