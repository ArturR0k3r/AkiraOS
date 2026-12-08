/**
 * @file app_manager.c
 * @brief AkiraOS App Manager Implementation
 *
 * Core app management: registry, lifecycle, installation, crash handling.
 */

#include "app_manager.h"
#include "akira_runtime.h"
#include <lib/mem_helper.h>
#include <lib/simple_json.h>
#include <lib/akpkg.h>
#include "../security/app_signing.h"
#include "../storage/fs_manager.h"
#include "../storage/sd_card.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include "../../akira.h"
#include "../../akira_platform_stubs.h"
#include <akira_hooks.h>
#include <akira_admission.h>
#include "../akira_abi_check.h"
#include "../manifest_parser.h"
#include <zephyr/fs/fs.h>
#include <zephyr/sys/crc.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef CONFIG_AKIRA_WASM_IPC
#include <runtime/akira_ipc.h>
#endif
#if defined(CONFIG_AKIRA_CRYSTAL)
#include <crystal/akira_seal.h>
#endif

#include "app_events.h"
#include <settings/settings.h>
LOG_MODULE_REGISTER(app_manager, CONFIG_AKIRA_LOG_LEVEL);

/* ===== Configuration ===== */

#define REGISTRY_PATH "/lfs/apps/registry.bin"
#define APPS_DIR "/lfs/apps"
#define REGISTRY_MAGIC 0x414B4150 /* "AKAP" */
#define REGISTRY_VERSION 1

/* IPC lifecycle topic — supervisor and other apps subscribe to this */
#ifdef CONFIG_AKIRA_WASM_IPC
#define AKIRA_LIFECYCLE_TOPIC "akira.lifecycle"
/* Payload layout matches akira_lifecycle_event_t in wasm_sample/include/akira_api.h */
typedef struct { char name[32]; int state; } akira_lc_evt_t;
#endif

/* WASM magic bytes: \0asm */
static const uint8_t WASM_MAGIC[] = {0x00, 0x61, 0x73, 0x6D};
/* AOT magic bytes: \0aot */
static const uint8_t AOT_MAGIC[] = {0x00, 0x61, 0x6F, 0x74};

static inline bool is_valid_wasm_or_aot(const void *binary, size_t size)
{
    if (size < 4) return false;
    return memcmp(binary, WASM_MAGIC, 4) == 0 ||
           memcmp(binary, AOT_MAGIC, 4) == 0;
}

static inline bool is_aot_binary(const void *binary, size_t size)
{
    return size >= 4 && memcmp(binary, AOT_MAGIC, 4) == 0;
}

static inline const char *binary_ext(const void *binary, size_t size)
{
    return is_aot_binary(binary, size) ? ".aot" : ".wasm";
}

/* ===== Internal Types ===== */

typedef struct
{
    uint32_t magic;
    uint8_t version;
    uint8_t app_count;
    uint16_t reserved;
    uint32_t crc;
} registry_header_t;

typedef struct
{
    char name[APP_NAME_MAX_LEN];
    size_t total_size;
    size_t received;
    app_source_t source;
    uint8_t *buffer;
    bool active;
} install_session_t;

/* ===== Static State ===== */

static app_entry_t AKIRA_BULK_BSS g_registry[CONFIG_AKIRA_APP_MAX_INSTALLED];
static uint8_t g_app_count = 0;
static bool g_initialized = false;
static K_MUTEX_DEFINE(g_registry_mutex);

#if defined(CONFIG_AKIRA_SD_XIP)
/* Transient app tracker — in-memory only, not persisted to flash.
 * Protected by g_registry_mutex (same lock as the registry). */
typedef struct
{
    char     name[APP_NAME_MAX_LEN];
    int32_t  container_id;
    app_state_t state;
    bool     in_use;
} transient_entry_t;

static transient_entry_t g_transient_apps[CONFIG_AKIRA_APP_MAX_RUNNING];

static transient_entry_t *find_transient_by_name(const char *name)
{
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_RUNNING; i++) {
        if (g_transient_apps[i].in_use &&
            strncmp(g_transient_apps[i].name, name, APP_NAME_MAX_LEN) == 0) {
            return &g_transient_apps[i];
        }
    }
    return NULL;
}

static transient_entry_t *find_transient_by_container(int32_t container_id)
{
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_RUNNING; i++) {
        if (g_transient_apps[i].in_use &&
            g_transient_apps[i].container_id == container_id) {
            return &g_transient_apps[i];
        }
    }
    return NULL;
}

static transient_entry_t *alloc_transient_slot(void)
{
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_RUNNING; i++) {
        if (!g_transient_apps[i].in_use) {
            memset(&g_transient_apps[i], 0, sizeof(g_transient_apps[i]));
            g_transient_apps[i].in_use = true;
            g_transient_apps[i].container_id = -1;
            return &g_transient_apps[i];
        }
    }
    return NULL;
}

static void free_transient_slot(transient_entry_t *t)
{
    if (t) {
        memset(t, 0, sizeof(*t));
    }
}
#endif /* CONFIG_AKIRA_SD_XIP */

/* Install sessions for chunked upload */
#define MAX_INSTALL_SESSIONS 2
static install_session_t g_sessions[MAX_INSTALL_SESSIONS];

/* State change callback */
static app_state_change_cb_t g_state_cb = NULL;
static void *g_state_cb_user = NULL;

/* Auto-restart work */
static struct k_work_delayable g_restart_work;
static char g_restart_app_name[APP_NAME_MAX_LEN];

/* ===== Forward Declarations ===== */

static int registry_load(void);
static int registry_save(void);
static app_entry_t *find_app_by_name(const char *name);
static app_entry_t *find_free_slot(void);
static int validate_wasm(const void *binary, size_t size);
static int save_app_binary(const char *name, const void *binary, size_t size);
static int delete_app_binary(const char *name);
static void set_app_state(app_entry_t *app, app_state_t new_state);
static void restart_work_handler(struct k_work *work);

#define SD_APPS_DIR "/SD:/apps"
static int ensure_dirs_exist(void);
static void app_manager_on_runtime_exit(int slot, int exit_code);

/* ===== Initialization ===== */

int app_manager_init(void)
{
    if (g_initialized)
    {
        LOG_WRN("App Manager already initialized");
        return 0;
    }

    LOG_INF("Initializing App Manager");

    /* Initialize Akira runtime (OCRE + storage) */
    int ret = akira_runtime_init();
    if (ret < 0)
    {
        LOG_ERR("Failed to initialize Akira runtime: %d", ret);
        return ret;
    }

    /* Ensure directories exist */
    ret = ensure_dirs_exist();
    if (ret < 0)
    {
        LOG_WRN("Failed to create app directories: %d", ret);
        /* Continue anyway - might be read-only */
    }

    /* Initialize registry */
    memset(g_registry, 0, sizeof(g_registry));
    memset(g_sessions, 0, sizeof(g_sessions));
    g_app_count = 0;

    /* Load registry from flash */
    ret = registry_load();
    if (ret < 0)
    {
        LOG_WRN("No registry found or load failed, starting fresh");
        registry_save();
    }
    else
    {
        LOG_INF("Loaded %d apps from registry", g_app_count);
    }

    /* Initialize restart work */
    k_work_init_delayable(&g_restart_work, restart_work_handler);

    /* Initialize the app event bus */
    app_events_init();

    /* Register exit callback so the app manager learns when a WASM thread
     * finishes and can transition its state to STOPPED automatically. */
    akira_runtime_set_exit_callback(app_manager_on_runtime_exit);

    g_initialized = true;
    LOG_INF("App Manager initialized, %d/%d slots used",
            g_app_count, CONFIG_AKIRA_APP_MAX_INSTALLED);

    return 0;
}

void app_manager_shutdown(void)
{
    if (!g_initialized)
    {
        return;
    }

    LOG_INF("Shutting down App Manager");

    /* Stop all running apps, without the registry lock: each app thread's
     * exit callback takes it. */
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++)
    {
        k_mutex_lock(&g_registry_mutex, K_FOREVER);
        int cid = -1;

        if (g_registry[i].state == APP_STATE_RUNNING && g_registry[i].container_id >= 0)
        {
            LOG_INF("Stopping app: %s (container %d)", g_registry[i].name, g_registry[i].container_id);
            cid = g_registry[i].container_id;
            g_registry[i].container_id = -1;
            g_registry[i].state = APP_STATE_STOPPED;
        }
        k_mutex_unlock(&g_registry_mutex);
        if (cid >= 0)
        {
            akira_runtime_stop(cid);
        }
    }

    /* Save registry */
    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    registry_save();
    k_mutex_unlock(&g_registry_mutex);

    g_initialized = false;
    LOG_INF("App Manager shutdown complete");
}

/* ===== Installation ===== */

/* Admission inputs that only some install paths have. */
struct install_extras
{
    const char *json;               /* manifest JSON stored next to the app */
    size_t json_len;
    const uint8_t *package_digest;  /* SHA-256(manifest || binary [|| model]) */
    const uint8_t *sig_ed25519;
    size_t sig_ed25519_len;
    const uint8_t *sig_mldsa44;
    size_t sig_mldsa44_len;
};

#define ADMISSION_RECORD_MAGIC   0x41444d31 /* "ADM1" */
#define ADMISSION_RECORD_VERSION 1

static void record_path(char *buf, size_t size, uint8_t id, const char *name)
{
    snprintf(buf, size, "%s/%03d_%s.adm", APPS_DIR, id, name);
}

static int record_save(uint8_t id, const char *name,
                       const struct akira_admission_record *rec)
{
    char path[APP_PATH_MAX_LEN];

    record_path(path, sizeof(path), id, name);
    ssize_t n = fs_manager_write_file(path, rec, sizeof(*rec));
    return n == (ssize_t)sizeof(*rec) ? 0 : (n < 0 ? (int)n : -EIO);
}

static int record_load(uint8_t id, const char *name, struct akira_admission_record *rec)
{
    char path[APP_PATH_MAX_LEN];

    record_path(path, sizeof(path), id, name);
    if (!fs_manager_exists(path))
    {
        return -ENOENT;
    }
    ssize_t n = fs_manager_read_file(path, rec, sizeof(*rec));
    if (n != (ssize_t)sizeof(*rec) || rec->magic != ADMISSION_RECORD_MAGIC ||
        rec->version != ADMISSION_RECORD_VERSION)
    {
        LOG_WRN("Ignoring malformed admission record %s", path);
        return -EINVAL;
    }
    return 0;
}

/* Run INSTALL admission (akira_admission.h) and the ABI / minimum-version gate
 * over one candidate. The manifest embedded in the binary is authoritative; a
 * JSON manifest (sidecar or package) is used only when the binary has none. */
static int admit_install(const char *app_name, const void *binary, size_t size,
                         app_source_t source, const struct install_extras *x,
                         struct akira_admission_result *res,
                         struct akira_admission_record *rec)
{
    akira_manifest_t *m = akira_malloc_buffer(sizeof(*m));
    uint8_t mf_hash[32];
    bool have_json = x && x->json && x->json_len > 0;
    int ret;

    if (!m)
    {
        return -ENOMEM;
    }

    bool parsed = manifest_parse_with_fallback((const uint8_t *)binary, size,
                                               have_json ? x->json : NULL,
                                               have_json ? x->json_len : 0, m) == 0;
    if (parsed)
    {
        ret = akira_abi_check_default(m);
        if (ret < 0)
        {
            akira_free_buffer(m);
            return ret;
        }
    }

    memset(rec, 0, sizeof(*rec));
    rec->magic = ADMISSION_RECORD_MAGIC;
    rec->version = ADMISSION_RECORD_VERSION;
    rec->source = (uint8_t)source;

    ret = app_compute_hash(binary, size, rec->binary_sha256);
    if (ret == 0 && have_json)
    {
        ret = app_compute_hash(x->json, x->json_len, mf_hash);
        memcpy(rec->manifest_sha256, mf_hash, sizeof(mf_hash));
    }
    if (ret != 0)
    {
        akira_free_buffer(m);
        return -EIO;
    }

    struct akira_admission_ctx ctx = {
        .phase = AKIRA_ADMISSION_INSTALL,
        .source = (enum akira_app_source)source,
        .name = app_name,
        .version = parsed ? m->version : "",
        .requested_caps = parsed && m->valid ? m->cap_mask : 0,
        .binary_sha256 = rec->binary_sha256,
        .manifest_sha256 = have_json ? rec->manifest_sha256 : NULL,
        .manifest_embedded = manifest_parse_wasm_section((const uint8_t *)binary,
                                                         size, m) == 0,
        .net_policy = parsed ? &m->net_policy : NULL,
        .package_digest = x ? x->package_digest : NULL,
        .sig_ed25519 = x ? x->sig_ed25519 : NULL,
        .sig_ed25519_len = x ? x->sig_ed25519_len : 0,
        .sig_mldsa44 = x ? x->sig_mldsa44 : NULL,
        .sig_mldsa44_len = x ? x->sig_mldsa44_len : 0,
        .manifest_json = have_json ? (const uint8_t *)x->json : NULL,
        .manifest_json_len = have_json ? x->json_len : 0,
    };

    ret = akira_admission_evaluate(&ctx, res);
    akira_free_buffer(m);
    if (ret != 0)
    {
        return ret;
    }

    rec->attested = res->attested ? 1 : 0;
    rec->cap_clamp = res->cap_clamp;
    memcpy(rec->signer_id, res->signer_id, sizeof(rec->signer_id));
    memcpy(rec->seal, res->seal, sizeof(rec->seal));
    return 0;
}

/* ===== XIP regions =====
 * An XIP AOT (wamrc --xip) is stored in a region of the xip_apps partition,
 * not in LittleFS, and runs in place from there. Regions are whole 64 KB
 * blocks (the MMU page), placed first-fit. Caller holds g_registry_mutex. */
#define XIP_BLOCK 0x10000u

static int xip_alloc(size_t size)
{
    const uint32_t cap = akira_runtime_xip_capacity() / XIP_BLOCK;
    const uint32_t need = DIV_ROUND_UP(size, XIP_BLOCK);
    uint32_t moff;
    size_t mlen;
    bool mapped = akira_runtime_xip_mapped(&moff, &mlen);

    for (uint32_t b = 0; b + need <= cap;)
    {
        uint32_t next = 0;

        for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++)
        {
            const app_entry_t *e = &g_registry[i];

            if (e->name[0] && e->xip_slot)
            {
                uint32_t s = e->xip_slot - 1, end = s + DIV_ROUND_UP(e->size, XIP_BLOCK);

                if (s < b + need && b < end)
                {
                    next = MAX(next, end);
                }
            }
        }
        /* The running XIP app's region, which may be a transient one. */
        if (mapped && moff / XIP_BLOCK < b + need &&
            b < moff / XIP_BLOCK + DIV_ROUND_UP(mlen, XIP_BLOCK))
        {
            next = MAX(next, moff / XIP_BLOCK + DIV_ROUND_UP(mlen, XIP_BLOCK));
        }
        if (!next)
        {
            return (int)b;
        }
        b = next;
    }
    return -ENOSPC;
}

/* Give an installed app's XIP binary its own region, instead of LittleFS.
 * The region holds it patched for this firmware, so `rec` is rebound to the
 * patched bytes (admission ran on the original ones). */
static int save_xip_binary(app_entry_t *app, const void *binary, size_t size,
                           struct akira_admission_record *rec)
{
    app->xip_slot = 0; /* its old region, if any, is free again */
    int b = xip_alloc(size);

    if (b < 0)
    {
        LOG_ERR("XIP: no %zu-byte gap in the xip_apps partition", size);
        return b;
    }
    uint8_t *patched = akira_malloc_buffer(size);

    if (!patched)
    {
        return -ENOMEM;
    }
    memcpy(patched, binary, size);
    int ret = akira_runtime_xip_patch(patched, size);

    if (ret == 0)
    {
        ret = app_compute_hash(patched, size, rec->binary_sha256) == 0 ? 0 : -EIO;
    }
    if (ret == 0)
    {
        ret = akira_runtime_xip_write(b * XIP_BLOCK, patched, size);
    }
    akira_free_buffer(patched);

    if (ret < 0)
    {
        return ret;
    }
    app->xip_slot = b + 1;

    /* A copy from an earlier non-XIP install would only waste LittleFS. */
    char path[APP_PATH_MAX_LEN];

    static const char *const exts[] = {".aot", ".wasm"};

    for (int i = 0; i < ARRAY_SIZE(exts); i++)
    {
        snprintf(path, sizeof(path), "%s/%03d_%s%s", APPS_DIR, app->id, app->name, exts[i]);
        if (fs_manager_exists(path))
        {
            (void)fs_manager_delete_file(path);
        }
    }
    return 0;
}

/* An XIP binary with no region of its own (SD apps): write it to free space
 * and map it. That space is free again once the app is unmapped. */
static uint8_t *xip_place(uint8_t *bin, size_t size)
{
    uint32_t off;
    size_t len;

    if (akira_runtime_xip_mapped(&off, &len))
    {
        return NULL; /* one XIP app at a time */
    }
    int b = xip_alloc(size);

    if (b < 0 || akira_runtime_xip_patch(bin, size) < 0 ||
        akira_runtime_xip_write(b * XIP_BLOCK, bin, size) < 0)
    {
        return NULL;
    }
    return akira_runtime_xip_map(b * XIP_BLOCK, size);
}

static int install_admitted(const char *name, const void *binary, size_t size,
                            const app_manifest_t *manifest, app_source_t source,
                            const struct install_extras *x)
{
    if (!g_initialized)
    {
        return -ENODEV;
    }

    if (!binary || size == 0)
    {
        return -EINVAL;
    }

    /* Validate WASM binary */
    int ret = validate_wasm(binary, size);
    if (ret < 0)
    {
        LOG_ERR("Invalid WASM binary");
        return ret;
    }

    /* Check size limit (an XIP app goes to the xip_apps partition instead) */
    bool xip = akira_runtime_is_xip_aot(binary, size);
    size_t max = xip ? akira_runtime_xip_capacity() : CONFIG_AKIRA_APP_MAX_SIZE_KB * 1024;

    if (size > max)
    {
        LOG_ERR("App too large: %zu > %zu", size, max);
        return -EFBIG;
    }

    /* Determine app name */
    char app_name[APP_NAME_MAX_LEN];
    if (name && name[0])
    {
        strncpy(app_name, name, APP_NAME_MAX_LEN - 1);
        app_name[APP_NAME_MAX_LEN - 1] = '\0';
    }
    else if (manifest && manifest->name[0])
    {
        strncpy(app_name, manifest->name, APP_NAME_MAX_LEN - 1);
        app_name[APP_NAME_MAX_LEN - 1] = '\0';
    }
    else
    {
        snprintf(app_name, APP_NAME_MAX_LEN, "app_%08x",
                 crc32_ieee((const uint8_t *)binary, size > 256 ? 256 : size));
    }

    /* Refuse an incompatible or unadmitted app before touching the registry. */
    struct akira_admission_result adm;
    struct akira_admission_record rec;

    ret = admit_install(app_name, binary, size, source, x, &adm, &rec);
    if (ret < 0)
    {
        return ret;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    /* Check if already exists */
    app_entry_t *existing = find_app_by_name(app_name);
    if (existing && existing->container_id >= 0)
    {
        /* Zero container_id under the lock first so a second concurrent install
         * thread sees -1 and skips the destroy. Then stop without the lock: the
         * app thread's exit callback takes g_registry_mutex, so stopping while
         * holding it stalls the join and frees the slot under a live thread. */
        int old_cid = existing->container_id;
        bool was_running = existing->state == APP_STATE_RUNNING;

        existing->container_id = -1;
        k_mutex_unlock(&g_registry_mutex);
        if (was_running)
        {
            akira_runtime_stop(old_cid);
        }
        akira_runtime_destroy(old_cid);
        k_mutex_lock(&g_registry_mutex, K_FOREVER);
        existing = find_app_by_name(app_name); /* may have changed meanwhile */
    }
    if (existing)
    {
        /* Update existing app */
        LOG_INF("Updating existing app: %s", app_name);
    }
    else
    {
        /* Find free slot */
        existing = find_free_slot();
        if (!existing)
        {
            LOG_ERR("No free slots, max %d apps", CONFIG_AKIRA_APP_MAX_INSTALLED);
            k_mutex_unlock(&g_registry_mutex);
            return -ENOMEM;
        }

        /* Assign ID */
        existing->id = (uint8_t)(existing - g_registry) + 1;
        g_app_count++;
    }

    /* Populate name BEFORE saving binary (so save_app_binary can find the entry) */
    strncpy(existing->name, app_name, APP_NAME_MAX_LEN);

    /* Save binary to flash */
    if (xip)
    {
        ret = save_xip_binary(existing, binary, size, &rec);
    }
    else
    {
        existing->xip_slot = 0;
        ret = save_app_binary(app_name, binary, size);
    }
    if (ret < 0)
    {
        LOG_ERR("Failed to save app binary: %d", ret);
        if (existing->name[0] == '\0')
        {
            g_app_count--;
        }
        existing->name[0] = '\0';  /* Clear name on failure */
        k_mutex_unlock(&g_registry_mutex);
        return ret;
    }

    /* Bind the admission verdict to these bytes. Without a record the app
     * loads unattested (and not at all under CONFIG_AKIRA_REQUIRE_SIGNED_APPS). */
    if (record_save(existing->id, app_name, &rec) < 0)
    {
        LOG_ERR("Failed to save admission record for %s", app_name);
    }

    /* Populate rest of entry */
    existing->source = source;
    existing->size = size;
    existing->container_id = -1;
    existing->crash_count = 0;
    existing->install_time = k_uptime_get_32() / 1000;
    existing->is_preloaded = (source == APP_SOURCE_FIRMWARE);

    /* Apply manifest or defaults */
    if (manifest)
    {
        strncpy(existing->version, manifest->version, APP_VERSION_MAX_LEN);
        existing->heap_kb = manifest->heap_kb;
        existing->stack_kb = manifest->stack_kb;
        existing->restart = manifest->restart;
    }
    else
    {
        strncpy(existing->version, "0.0.0", APP_VERSION_MAX_LEN);
        existing->heap_kb = CONFIG_AKIRA_APP_DEFAULT_HEAP_KB;
        existing->stack_kb = CONFIG_AKIRA_APP_DEFAULT_STACK_KB;
        existing->restart.enabled = false;
        existing->restart.max_retries = CONFIG_AKIRA_APP_MAX_RETRIES;
        existing->restart.delay_ms = CONFIG_AKIRA_APP_RESTART_DELAY_MS;
    }

    set_app_state(existing, APP_STATE_INSTALLED);

    /* Save registry */
    registry_save();

    k_mutex_unlock(&g_registry_mutex);

    LOG_INF("Installed app: %s (ID: %d, size: %zu, %s)", app_name, existing->id, size,
            adm.attested ? "attested" : "unattested");
    akira_hooks_emit_app(AKIRA_HOOK_APP_INSTALLED, app_name, existing->id, -1,
                         existing->version, 0);
    return existing->id;
}

int app_manager_install(const char *name, const void *binary, size_t size,
                        const app_manifest_t *manifest, app_source_t source)
{
    return install_admitted(name, binary, size, manifest, source, NULL);
}

int app_manager_register_installed(const char *name, const char *tmp_path, size_t size,
                                   app_source_t source, bool use_sd)
{
    if (!g_initialized)
    {
        return -ENODEV;
    }

    if (!name || !name[0] || !tmp_path || size == 0)
    {
        return -EINVAL;
    }

    /* Peek the header already written to tmp_path — validates the binary
     * and picks the .wasm/.aot extension, same as save_app_binary() does
     * from an in-memory buffer, just read back from disk instead. It also
     * tells an XIP AOT, which goes to the xip_apps partition (flash installs). */
    uint8_t magic[24];
    ssize_t peeked = fs_manager_read_file(tmp_path, magic, sizeof(magic));
    if (peeked < 4 || !is_valid_wasm_or_aot(magic, (size_t)peeked))
    {
        LOG_ERR("Invalid WASM/AOT magic at %s", tmp_path);
        return -EINVAL;
    }
    const char *ext = binary_ext(magic, (size_t)peeked);
    bool xip = !use_sd && akira_runtime_is_xip_aot(magic, (size_t)peeked);
    size_t max = xip ? akira_runtime_xip_capacity() : CONFIG_AKIRA_APP_MAX_SIZE_KB * 1024;

    if (size > max)
    {
        LOG_ERR("App too large: %zu > %zu", size, max);
        return -EFBIG;
    }

    char app_name[APP_NAME_MAX_LEN];
    strncpy(app_name, name, APP_NAME_MAX_LEN - 1);
    app_name[APP_NAME_MAX_LEN - 1] = '\0';

    /* Same INSTALL admission and ABI gate as every other install path. The
     * binary is only on disk, so read it back once (PSRAM-preferred) for the
     * hashes; the admission record then binds these bytes. */
    struct akira_admission_result adm;
    struct akira_admission_record rec;
    uint8_t *bin = akira_malloc_buffer(size);

    if (!bin)
    {
        LOG_ERR("No memory to admit %s (%zu B)", app_name, size);
        return -ENOMEM;
    }
    ssize_t got = fs_manager_read_file(tmp_path, bin, size);
    int ret = got == (ssize_t)size
                  ? admit_install(app_name, bin, size, source, NULL, &adm, &rec)
                  : (got < 0 ? (int)got : -EIO);
    if (ret < 0 || !xip)
    {
        akira_free_buffer(bin); /* an XIP binary is written from it below */
        bin = NULL;
    }
    if (ret < 0)
    {
        LOG_ERR("Refusing %s: %d", app_name, ret);
        return ret;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    app_entry_t *existing = find_app_by_name(app_name);
    bool was_new = false;
    if (existing && existing->container_id >= 0)
    {
        /* As in install_admitted(): zero container_id under the lock, then
         * stop and destroy without it (the app thread's exit callback takes
         * g_registry_mutex). */
        int old_cid = existing->container_id;
        bool was_running = existing->state == APP_STATE_RUNNING;

        existing->container_id = -1;
        k_mutex_unlock(&g_registry_mutex);
        if (was_running)
        {
            akira_runtime_stop(old_cid);
        }
        akira_runtime_destroy(old_cid);
        k_mutex_lock(&g_registry_mutex, K_FOREVER);
        existing = find_app_by_name(app_name); /* may have changed meanwhile */
    }
    if (!existing)
    {
        existing = find_free_slot();
        if (!existing)
        {
            LOG_ERR("No free slots, max %d apps", CONFIG_AKIRA_APP_MAX_INSTALLED);
            k_mutex_unlock(&g_registry_mutex);
            akira_free_buffer(bin);
            return -ENOMEM;
        }
        existing->id = (uint8_t)(existing - g_registry) + 1;
        was_new = true;
    }

    strncpy(existing->name, app_name, APP_NAME_MAX_LEN);

    char final_path[APP_PATH_MAX_LEN];
    if (use_sd)
    {
        snprintf(final_path, sizeof(final_path), "%s/%s%s", SD_APPS_DIR, app_name, ext);
    }
    else
    {
        snprintf(final_path, sizeof(final_path), "%s/%03d_%s%s", APPS_DIR, existing->id,
                 app_name, ext);
    }

    if (xip)
    {
        ret = save_xip_binary(existing, bin, size, &rec);
        akira_free_buffer(bin);
        if (ret == 0)
        {
            (void)fs_manager_delete_file(tmp_path);
            strcpy(final_path, "xip_apps");
        }
    }
    else
    {
        existing->xip_slot = 0;
        ret = fs_manager_rename(tmp_path, final_path);
    }
    if (ret < 0)
    {
        LOG_ERR("Failed to store %s -> %s: %d", tmp_path, final_path, ret);
        /* g_app_count is only bumped on success below, so nothing to undo
         * here. Only free the slot if we newly claimed one — a failed
         * re-registration of an EXISTING app must leave its entry intact
         * (its old on-disk binary is still there). */
        if (was_new)
        {
            existing->name[0] = '\0';
        }
        k_mutex_unlock(&g_registry_mutex);
        return ret;
    }

    if (was_new)
    {
        g_app_count++;
    }

    /* Bind the admission verdict to these bytes (flash installs; SD entries
     * are in-memory only and load without a record, like SD-XIP apps). */
    if (!use_sd && record_save(existing->id, app_name, &rec) < 0)
    {
        LOG_ERR("Failed to save admission record for %s", app_name);
    }

    /* use_sd overrides the caller's source: path lookup and registry
     * persistence key off ->source == APP_SOURCE_SD, not install origin. */
    existing->source = use_sd ? APP_SOURCE_SD : source;
    existing->size = size;
    existing->container_id = -1;
    existing->crash_count = 0;
    existing->install_time = k_uptime_get_32() / 1000;
    existing->is_preloaded = false;
    strncpy(existing->version, "0.0.0", APP_VERSION_MAX_LEN);
    existing->heap_kb = CONFIG_AKIRA_APP_DEFAULT_HEAP_KB;
    existing->stack_kb = CONFIG_AKIRA_APP_DEFAULT_STACK_KB;
    existing->restart.enabled = false;
    existing->restart.max_retries = CONFIG_AKIRA_APP_MAX_RETRIES;
    existing->restart.delay_ms = CONFIG_AKIRA_APP_RESTART_DELAY_MS;

    set_app_state(existing, APP_STATE_INSTALLED);
    registry_save();

    k_mutex_unlock(&g_registry_mutex);

    LOG_INF("Registered app: %s (ID: %d, size: %zu, path: %s, %s)", app_name, existing->id,
            size, final_path, adm.attested ? "attested" : "unattested");
    akira_hooks_emit_app(AKIRA_HOOK_APP_INSTALLED, app_name, existing->id, -1,
                         existing->version, 0);
    return existing->id;
}

int app_manager_install_from_path(const char *path)
{
    if (!path)
    {
        return -EINVAL;
    }

    /* Get file size using fs_manager */
    ssize_t size = fs_manager_get_size(path);
    if (size < 0)
    {
        LOG_ERR("Failed to get size of %s: %zd", path, size);
        return (int)size;
    }

    if (size > CONFIG_AKIRA_APP_MAX_SIZE_KB * 1024)
    {
        LOG_ERR("App too large: %zd bytes", size);
        return -EFBIG;
    }

    /* Allocate buffer */
    uint8_t *buffer = akira_malloc_buffer(size);
    if (!buffer)
    {
        LOG_ERR("Failed to allocate %zd bytes", size);
        return -ENOMEM;
    }

    /* Read file using fs_manager */
    ssize_t bytes_read = fs_manager_read_file(path, buffer, size);
    if (bytes_read != size)
    {
        LOG_ERR("Read failed: %zd != %zd", bytes_read, size);
        akira_free_buffer(buffer);
        return -EIO;
    }

    /* Extract name from path */
    const char *filename = strrchr(path, '/');
    filename = filename ? filename + 1 : path;

    char name[APP_NAME_MAX_LEN];
    strncpy(name, filename, APP_NAME_MAX_LEN - 1);
    name[APP_NAME_MAX_LEN - 1] = '\0';

    /* Remove .wasm or .aot or .akpkg extension */
    char *ext = strstr(name, ".wasm");
    if (!ext) ext = strstr(name, ".aot");
    if (!ext) ext = strstr(name, ".akpkg");
    if (ext)
    {
        *ext = '\0';
    }

    /* Determine source from path */
    app_source_t source = APP_SOURCE_UNKNOWN;
    if (strstr(path, "/SD:") || strstr(path, "/sd/") || strstr(path, "/sd:"))
    {
        source = APP_SOURCE_SD;
    }
    else if (strstr(path, "/usb/"))
    {
        source = APP_SOURCE_USB;
    }

    /* Detect .akpkg (gzip-compressed tar) and route through the akpkg installer */
    if (akpkg_is_gzip(buffer, (size_t)bytes_read)) {
        int r = app_manager_install_akpkg(name, APP_NAME_MAX_LEN, buffer, (size_t)bytes_read, source);
        akira_free_buffer(buffer);
        return r;
    }

    /* Try to load manifest — heap-allocate to avoid blowing the shell stack */
    app_manifest_t manifest;
    char manifest_path[APP_PATH_MAX_LEN];
    snprintf(manifest_path, sizeof(manifest_path), "%.*s.json",
             (int)(ext ? ext - name : strlen(name)), path);

    char *json = akira_malloc_buffer(512);
    if (!json)
    {
        akira_free_buffer(buffer);
        return -ENOMEM;
    }
    ssize_t mf_size = fs_manager_read_file(manifest_path, json, 511);
    if (mf_size > 0)
    {
        json[mf_size] = '\0';
        if (app_manifest_parse(json, mf_size, &manifest) == 0)
        {
            struct install_extras x = { .json = json, .json_len = (size_t)mf_size };
            int ret = install_admitted(name, buffer, size, &manifest, source, &x);
            akira_free_buffer(buffer);
            if (ret > 0) {
                /* Persist the manifest JSON alongside the saved binary so
                 * app_manager_start() can pass it to akira_runtime_install_with_manifest()
                 * even when the WASM has no embedded .akira.manifest section. */
                char stored_json_path[APP_PATH_MAX_LEN];
                snprintf(stored_json_path, sizeof(stored_json_path),
                         "%s/%03d_%s.json", APPS_DIR, (uint8_t)ret, name);
                fs_manager_write_file(stored_json_path, json, (size_t)mf_size);
            }
            akira_free_buffer(json);
            return ret;
        }
    }

    /* Install without manifest */
    akira_free_buffer(json);
    int ret = app_manager_install(name, buffer, size, NULL, source);
    akira_free_buffer(buffer);
    return ret;
}

int app_manager_uninstall(const char *name)
{
    if (!g_initialized || !name)
    {
        return -EINVAL;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    app_entry_t *app = find_app_by_name(name);
    if (!app)
    {
        k_mutex_unlock(&g_registry_mutex);
        LOG_WRN("App not found: %s", name);
        return -ENOENT;
    }

    if (app->is_preloaded)
    {
        k_mutex_unlock(&g_registry_mutex);
        LOG_ERR("Cannot uninstall preloaded app: %s", name);
        return -EPERM;
    }

    /* Stop and destroy without the registry lock (the app thread's exit
     * callback takes it); container_id = -1 first so nobody else reuses it. */
    if (app->container_id >= 0)
    {
        int cid = app->container_id;

        app->container_id = -1;
        k_mutex_unlock(&g_registry_mutex);
        akira_runtime_uninstall(name, cid);
        k_mutex_lock(&g_registry_mutex, K_FOREVER);
        app = find_app_by_name(name);
        if (!app)
        {
            k_mutex_unlock(&g_registry_mutex);
            return -ENOENT; /* uninstalled concurrently */
        }
    }

    /* Delete app binary */
    if(delete_app_binary(name) < 0){
        LOG_WRN("Failed to delete app: %s",name);
    }

    /* Drop its private settings namespace, or stale namespaces use up the
     * all-apps key budget. */
    (void)akira_settings_app_purge(name);

    int uninstalled_id = app->id;

    /* Clear entry */
    memset(app, 0, sizeof(app_entry_t));
    g_app_count--;

    /* Save registry */
    registry_save();

    k_mutex_unlock(&g_registry_mutex);

    LOG_INF("Uninstalled app: %s", name);
    akira_hooks_emit_app(AKIRA_HOOK_APP_UNINSTALLED, name, uninstalled_id, -1, NULL, 0);
    return 0;
}

/* ===== Lifecycle ===== */

int app_manager_start(const char *name)
{
    if (!g_initialized || !name)
    {
        return -EINVAL;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    app_entry_t *app = find_app_by_name(name);
    if (!app)
    {
        k_mutex_unlock(&g_registry_mutex);
        return -ENOENT;
    }

    if (app->state == APP_STATE_RUNNING)
    {
        k_mutex_unlock(&g_registry_mutex);
        return 0; /* Already running */
    }

    if (app->state == APP_STATE_FAILED)
    {
        /* Reset crash counter on explicit start */
        app->crash_count = 0;
    }

    /* Check concurrent limit */
    int running = app_manager_get_running_count();
    if (running >= CONFIG_AKIRA_APP_MAX_RUNNING)
    {
        k_mutex_unlock(&g_registry_mutex);
        LOG_ERR("Max concurrent apps reached (%d)", CONFIG_AKIRA_APP_MAX_RUNNING);
        return -EBUSY;
    }

    /* Load app binary if not loaded */
    if (app->container_id < 0)
    {
        uint8_t *buffer;
        size_t bin_size = app->size;

        if (app->xip_slot)
        {
            /* Its own region of the xip_apps partition: no LittleFS read. */
            buffer = akira_runtime_xip_map((app->xip_slot - 1) * XIP_BLOCK, bin_size);
            if (!buffer)
            {
                k_mutex_unlock(&g_registry_mutex);
                LOG_ERR("XIP: cannot map '%s' (another XIP app running?)", name);
                return -EBUSY;
            }
        }
        else
        {
            char path[APP_PATH_MAX_LEN];
            if (app->source == APP_SOURCE_SD) {
                /* SD app — read directly from card, try .aot first */
                snprintf(path, sizeof(path), "%s/%s.aot", SD_APPS_DIR, app->name);
                if (!fs_manager_exists(path)) {
                    snprintf(path, sizeof(path), "%s/%s.wasm", SD_APPS_DIR, app->name);
                }
                if (!fs_manager_exists(path)) {
                    k_mutex_unlock(&g_registry_mutex);
                    LOG_ERR("SD app not found (card removed?): %s", app->name);
                    return -ENOENT;
                }
            } else {
                /* Flash app — read from persistent storage */
                snprintf(path, sizeof(path), "%s/%03d_%s.aot",
                         APPS_DIR, app->id, app->name);
                if (!fs_manager_exists(path)) {
                    snprintf(path, sizeof(path), "%s/%03d_%s.wasm",
                             APPS_DIR, app->id, app->name);
                }
            }

            /* Use PSRAM-preferred allocator — app binaries can be 100+ KB */
            buffer = akira_malloc_buffer(app->size);
            if (!buffer)
            {
                k_mutex_unlock(&g_registry_mutex);
                return -ENOMEM;
            }

            ssize_t bytes_read = fs_manager_read_file(path, buffer, app->size);
            if (bytes_read < 0)
            {
                akira_free_buffer(buffer);
                k_mutex_unlock(&g_registry_mutex);
                LOG_ERR("Failed to read app binary: %s (err %zd)", path, bytes_read);
                return (int)bytes_read;
            }

            if (bytes_read != app->size)
            {
                akira_free_buffer(buffer);
                k_mutex_unlock(&g_registry_mutex);
                LOG_ERR("App binary size mismatch: expected %zu, got %zd", app->size, bytes_read);
                return -EIO;
            }

            /* An XIP build with no region of its own (an SD app) runs in place
             * from free space in xip_apps; drop the PSRAM copy. */
            if (akira_runtime_is_xip_aot(buffer, bin_size))
            {
                uint8_t *xip = xip_place(buffer, bin_size);

                akira_free_buffer(buffer);
                if (!xip)
                {
                    k_mutex_unlock(&g_registry_mutex);
                    LOG_ERR("XIP: cannot place '%s' in the xip_apps partition", name);
                    return -EBUSY;
                }
                buffer = xip;
            }
        }

        /* Install into Akira runtime (saves binary + creates container). */
        char *manifest_json = NULL;
        char json_path[APP_PATH_MAX_LEN];
        snprintf(json_path, sizeof(json_path), "%s/%03d_%s.json",
                 APPS_DIR, app->id, app->name);
        ssize_t json_len = -1;
        if (fs_manager_exists(json_path)) {
            ssize_t json_file_size = fs_manager_get_size(json_path);
            if (json_file_size > 0) {
                manifest_json = akira_malloc_buffer((size_t)json_file_size + 1);
                if (manifest_json) {
                    json_len = fs_manager_read_file(json_path, manifest_json,
                                                    (size_t)json_file_size);
                    if (json_len > 0) {
                        manifest_json[json_len] = '\0';
                        LOG_INF("Using stored manifest JSON for %s (%zd bytes)", name, json_len);
                    } else {
                        akira_free_buffer(manifest_json);
                        manifest_json = NULL;
                    }
                }
            }
        }

        struct akira_admission_record rec;
        bool have_rec = record_load(app->id, app->name, &rec) == 0;

        /* Hand the read buffer over instead of having the runtime copy it:
         * no second full copy of the app in PSRAM while it loads. */
        int load_ret = akira_runtime_install_admitted_owned(
            name, buffer, bin_size,
            json_len > 0 ? manifest_json : NULL,
            json_len > 0 ? (size_t)json_len : 0,
            have_rec ? &rec : NULL);
        akira_free_buffer(manifest_json);

        if (load_ret < 0)
        {
            k_mutex_unlock(&g_registry_mutex);
            LOG_ERR("Failed to install app into Akira runtime: %d", load_ret);
            return load_ret;
        }

        app->container_id = load_ret;
    }

    int container_id = app->container_id;
    k_mutex_unlock(&g_registry_mutex);

    int ret = akira_runtime_start(container_id);

    /* Re-acquire to update registry state atomically. */
    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    /* Re-find the entry: a concurrent uninstall is theoretically possible. */
    app = find_app_by_name(name);
    if (!app) {
        k_mutex_unlock(&g_registry_mutex);
        if (ret == 0) {
            /* App started but registry entry vanished — stop the orphan slot. */
            akira_runtime_stop(container_id);
        }
        return -ENOENT;
    }

    if (ret < 0)
    {
        LOG_ERR("Failed to start app: %d", ret);
        /* The module was loaded into the runtime slot but the thread never
         * started.  Without explicit cleanup the slot stays occupied (used=true,
         * module loaded) and every subsequent launch fills another slot until
         * "No free slots" makes ALL apps unlaunchable.
         * Destroy the slot now so it can be reused on the next start attempt. */
        set_app_state(app, APP_STATE_ERROR);
        app->container_id = -1;
        k_mutex_unlock(&g_registry_mutex);
        akira_runtime_destroy(container_id);
        return ret;
    }

    app->last_start_time = k_uptime_get_32() / 1000;
    set_app_state(app, APP_STATE_RUNNING);
    registry_save();

    /* Snapshot name before unlock for post-unlock IPC publish.
     * IPC has its own separate mutex (g_ipc_mutex) — safe to call after
     * g_registry_mutex is released.  Never publish while holding the mutex
     * to keep lock scope short and avoid unexpected hold-time increases. */
    char lc_name[APP_NAME_MAX_LEN];
    strncpy(lc_name, app->name, APP_NAME_MAX_LEN);
    int lc_id = app->id;
    k_mutex_unlock(&g_registry_mutex);

    akira_hooks_emit_app(AKIRA_HOOK_APP_STARTED, lc_name, lc_id, container_id, NULL, 0);

#ifdef CONFIG_AKIRA_WASM_IPC
    {
        akira_lc_evt_t ev;
        strncpy(ev.name, lc_name, sizeof(ev.name));
        ev.state = (int)APP_STATE_RUNNING;
        akira_ipc_publish(AKIRA_LIFECYCLE_TOPIC, &ev, sizeof(ev));
    }
#endif

    LOG_INF("Started app: %s", name);
    return 0;
}

int app_manager_stop(const char *name)
{
    if (!g_initialized || !name)
    {
        return -EINVAL;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    app_entry_t *app = find_app_by_name(name);
    if (!app)
    {
#if defined(CONFIG_AKIRA_SD_XIP)
        /* Check transient (SD XIP) apps — same mutex-release-before-stop
         * pattern used by the regular stop path to avoid deadlock with the
         * exit callback that also needs g_registry_mutex. */
        transient_entry_t *t = find_transient_by_name(name);
        if (t) {
            int t_container_id = t->container_id;
            /* Invalidate container_id so the exit callback won't
             * double-process this entry as a "natural exit". */
            t->container_id = -1;
            k_mutex_unlock(&g_registry_mutex);

            int ret = akira_runtime_stop(t_container_id);

            k_mutex_lock(&g_registry_mutex, K_FOREVER);
            t = find_transient_by_name(name);
            if (t) { free_transient_slot(t); }
            k_mutex_unlock(&g_registry_mutex);

            LOG_INF("Stopped transient SD app: %s", name);
            return ret < 0 ? ret : 0;
        }
#endif /* CONFIG_AKIRA_SD_XIP */
        k_mutex_unlock(&g_registry_mutex);
        return -ENOENT;
    }

    if (app->state != APP_STATE_RUNNING)
    {
        k_mutex_unlock(&g_registry_mutex);
        return 0; /* Not running */
    }

    if (app->container_id < 0)
    {
        k_mutex_unlock(&g_registry_mutex);
        LOG_ERR("App has no container ID");
        return -EINVAL;
    }

    /* Snapshot and invalidate the container_id BEFORE releasing the mutex.
     * This prevents a concurrent app_manager_start from picking up the stale
     * slot ID while the thread is still being torn down. */
    int container_id = app->container_id;
    app->container_id = -1;

    /* Snapshot name before unlock for post-unlock IPC publish */
    char lc_name_s[APP_NAME_MAX_LEN];
    strncpy(lc_name_s, app->name, APP_NAME_MAX_LEN);

    /* Release g_registry_mutex BEFORE calling akira_runtime_stop().
     *
     * akira_runtime_stop() calls k_thread_join() to wait for the WASM app
     * thread to finish.  That thread's cleanup (wasm_app_thread_fn thread_exit
     * label) calls g_exit_cb → app_manager_on_runtime_exit() which needs
     * g_registry_mutex.  Holding the mutex here would deadlock:
     *   this thread:  holds mutex, blocks in k_thread_join
     *   WASM thread:  tries k_mutex_lock(registry) → blocks
     *   k_thread_join never completes → permanent freeze
     * By releasing the mutex first, the exit callback runs freely while we
     * wait for the thread to die.  We re-acquire below to finalize state. */
    k_mutex_unlock(&g_registry_mutex);

    int ret = akira_runtime_stop(container_id);
    if (ret == -EBUSY)
    {
        /* Inside a lock-holding native: it was asked to stop and its thread
         * ends when that call returns, freeing its runtime slot itself. */
        LOG_WRN("App '%s' is inside a system call: it stops when the call returns",
                lc_name_s);
    }
    else if (ret < 0)
    {
        LOG_ERR("Failed to stop app: %d", ret);
    }
    /* Even on failure, update registry to reflect the stopped state so
     * the app can be restarted cleanly (in a new runtime slot). */

    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    app = find_app_by_name(name); /* re-find: mutex was temporarily released */
    if (app)
    {
        set_app_state(app, APP_STATE_STOPPED);
        if (app->container_id >= 0) {
            /* Shouldn't happen, but defensively clear if exit_cb didn't. */
            app->container_id = -1;
        }
        registry_save();
    }
    k_mutex_unlock(&g_registry_mutex);

#ifdef CONFIG_AKIRA_WASM_IPC
    {
        akira_lc_evt_t ev;
        strncpy(ev.name, lc_name_s, sizeof(ev.name));
        ev.state = (int)APP_STATE_STOPPED;
        akira_ipc_publish(AKIRA_LIFECYCLE_TOPIC, &ev, sizeof(ev));
    }
#endif

    LOG_INF("Stopped app: %s", name);
    return ret < 0 ? ret : 0;
}

int app_manager_restart(const char *name)
{
    if (!g_initialized || !name)
    {
        return -EINVAL;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    app_entry_t *app = find_app_by_name(name);
    if (!app)
    {
        k_mutex_unlock(&g_registry_mutex);
        return -ENOENT;
    }

    /* Reset crash counter */
    app->crash_count = 0;

    /* Stop if running — must release mutex first (same deadlock reason as
     * app_manager_stop: akira_runtime_stop's k_thread_join waits for the
     * WASM thread which needs g_registry_mutex in its exit callback). */
    int container_id = app->container_id;
    if (app->state == APP_STATE_RUNNING && container_id >= 0)
    {
        app->container_id = -1; /* prevent stale reuse */
        k_mutex_unlock(&g_registry_mutex);
        akira_runtime_stop(container_id);
        k_mutex_lock(&g_registry_mutex, K_FOREVER);
        app = find_app_by_name(name);
        if (!app) {
            k_mutex_unlock(&g_registry_mutex);
            return -ENOENT;
        }
        set_app_state(app, APP_STATE_STOPPED);
    }

    k_mutex_unlock(&g_registry_mutex);

    /* Start again */
    return app_manager_start(name);
}

/* ===== Query ===== */

uint32_t app_manager_identity(const char *name)
{
    uint32_t id = 0;

    if (!g_initialized || !name)
    {
        return 0;
    }
    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    app_entry_t *app = find_app_by_name(name);

    if (app)
    {
        size_t nl = 0, vl = 0;

        while (nl < APP_NAME_MAX_LEN && app->name[nl]) nl++;
        while (vl < APP_VERSION_MAX_LEN && app->version[vl]) vl++;
        id = crc32_ieee((const uint8_t *)app->name, nl);
        id = crc32_ieee_update(id, (const uint8_t *)app->version, vl);
        id = crc32_ieee_update(id, (const uint8_t *)&app->size, sizeof(app->size));
        id = crc32_ieee_update(id, (const uint8_t *)&app->install_time,
                               sizeof(app->install_time));
        id = id ? id : 1; /* 0 means "not installed" */
    }
    k_mutex_unlock(&g_registry_mutex);
    return id;
}

int app_manager_list(app_info_t *out_list, int max_count)
{
    if (!g_initialized || !out_list || max_count <= 0)
    {
        return -EINVAL;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    int count = 0;
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED && count < max_count; i++)
    {
        if (g_registry[i].name[0] != '\0')
        {
            out_list[count].id = g_registry[i].id;
            strncpy(out_list[count].name, g_registry[i].name, APP_NAME_MAX_LEN);
            strncpy(out_list[count].version, g_registry[i].version, APP_VERSION_MAX_LEN);
            out_list[count].state = g_registry[i].state;
            out_list[count].size = g_registry[i].size;
            out_list[count].heap_kb = g_registry[i].heap_kb;
            out_list[count].stack_kb = g_registry[i].stack_kb;
            out_list[count].crash_count = g_registry[i].crash_count;
            out_list[count].auto_restart = g_registry[i].restart.enabled;
            out_list[count].has_update = g_registry[i].has_update;
            strncpy(out_list[count].available_version, g_registry[i].available_version,
                   APP_VERSION_MAX_LEN);
            if (g_registry[i].container_id >= 0) {
                akira_runtime_get_commands_json(g_registry[i].container_id,
                        out_list[count].commands_json, sizeof(out_list[count].commands_json));
                out_list[count].cap_mask = akira_runtime_get_cap_mask(g_registry[i].container_id);
            } else {
                strncpy(out_list[count].commands_json, "[]", sizeof(out_list[count].commands_json));
                out_list[count].cap_mask = 0;
            }
            count++;
        }
    }

#if defined(CONFIG_AKIRA_SD_XIP)
    /* Append transient (SD XIP) entries */
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_RUNNING && count < max_count; i++) {
        if (g_transient_apps[i].in_use) {
            out_list[count].id = 0xFF; /* sentinel: not in persistent registry */
            strncpy(out_list[count].name, g_transient_apps[i].name, APP_NAME_MAX_LEN);
            strncpy(out_list[count].version, "sd-xip", APP_VERSION_MAX_LEN);
            out_list[count].state = g_transient_apps[i].state;
            out_list[count].size = 0;
            out_list[count].heap_kb = 0;
            out_list[count].stack_kb = 0;
            out_list[count].crash_count = 0;
            out_list[count].auto_restart = false;
            out_list[count].has_update = false;
            out_list[count].available_version[0] = '\0';
            if (g_transient_apps[i].container_id >= 0) {
                akira_runtime_get_commands_json(g_transient_apps[i].container_id,
                        out_list[count].commands_json, sizeof(out_list[count].commands_json));
                out_list[count].cap_mask = akira_runtime_get_cap_mask(g_transient_apps[i].container_id);
            } else {
                strncpy(out_list[count].commands_json, "[]", sizeof(out_list[count].commands_json));
                out_list[count].cap_mask = 0;
            }
            count++;
        }
    }
#endif /* CONFIG_AKIRA_SD_XIP */

    k_mutex_unlock(&g_registry_mutex);
    return count;
}

app_info_t *app_manager_list_alloc(int *out_count)
{
    if (!out_count)
    {
        return NULL;
    }

    app_info_t *list = akira_malloc_buffer(sizeof(app_info_t) * APP_MANAGER_LIST_CAPACITY);
    if (!list)
    {
        *out_count = -ENOMEM;
        return NULL;
    }

    int count = app_manager_list(list, APP_MANAGER_LIST_CAPACITY);
    if (count < 0)
    {
        akira_free_buffer(list);
        *out_count = count;
        return NULL;
    }

    *out_count = count;
    return list;
}

int app_manager_get_info(const char *name, app_info_t *out_info)
{
    if (!g_initialized || !name || !out_info)
    {
        return -EINVAL;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    app_entry_t *app = find_app_by_name(name);
    if (!app)
    {
        k_mutex_unlock(&g_registry_mutex);
        return -ENOENT;
    }

    out_info->id = app->id;
    strncpy(out_info->name, app->name, APP_NAME_MAX_LEN);
    strncpy(out_info->version, app->version, APP_VERSION_MAX_LEN);
    out_info->state = app->state;
    out_info->size = app->size;
    out_info->heap_kb = app->heap_kb;
    out_info->stack_kb = app->stack_kb;
    out_info->crash_count = app->crash_count;
    out_info->auto_restart = app->restart.enabled;
    out_info->has_update = app->has_update;
    strncpy(out_info->available_version, app->available_version, APP_VERSION_MAX_LEN);
    if (app->container_id >= 0) {
        akira_runtime_get_commands_json(app->container_id, out_info->commands_json,
                sizeof(out_info->commands_json));
        out_info->cap_mask = akira_runtime_get_cap_mask(app->container_id);
    } else {
        strncpy(out_info->commands_json, "[]", sizeof(out_info->commands_json));
        out_info->cap_mask = 0;
    }

    k_mutex_unlock(&g_registry_mutex);
    return 0;
}

app_state_t app_manager_get_state(const char *name)
{
    if (!g_initialized || !name)
    {
        return APP_STATE_NEW;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    app_entry_t *app = find_app_by_name(name);
    app_state_t state = app ? app->state : APP_STATE_NEW;
#if defined(CONFIG_AKIRA_SD_XIP)
    if (!app) {
        transient_entry_t *t = find_transient_by_name(name);
        if (t) { state = t->state; }
    }
#endif
    k_mutex_unlock(&g_registry_mutex);

    return state;
}

int app_manager_set_update_available(const char *name, const char *version)
{
    if (!g_initialized || !name || !version)
    {
        return -EINVAL;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    app_entry_t *app = find_app_by_name(name);
    if (!app)
    {
        k_mutex_unlock(&g_registry_mutex);
        return -ENOENT;
    }

    app->has_update = true;
    strncpy(app->available_version, version, APP_VERSION_MAX_LEN - 1);
    app->available_version[APP_VERSION_MAX_LEN - 1] = '\0';

    k_mutex_unlock(&g_registry_mutex);
    LOG_INF("Update available for %s: %s", name, version);
    return 0;
}

int app_manager_get_count(void)
{
    return g_initialized ? g_app_count : 0;
}

int app_manager_get_running_count(void)
{
    if (!g_initialized)
    {
        return 0;
    }

    /* g_registry_mutex is reentrant in Zephyr (same thread may re-lock).
     * This function is called both externally and from app_manager_start()
     * which already holds the mutex — re-entry is safe. */
    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    int count = 0;
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++)
    {
        if (g_registry[i].state == APP_STATE_RUNNING)
        {
            count++;
        }
    }
    k_mutex_unlock(&g_registry_mutex);
    return count;
}

/* ===== Storage Scanning ===== */

int app_manager_scan_dir(const char *path, char names[][APP_NAME_MAX_LEN], int max_count)
{
    if (!path || !names || max_count <= 0)
    {
        return -EINVAL;
    }

    struct fs_dir_t dir;
    fs_dir_t_init(&dir);

    int ret = fs_opendir(&dir, path);
    if (ret < 0)
    {
        LOG_ERR("Failed to open directory: %s (%d)", path, ret);
        return ret;
    }

    int count = 0;
    struct fs_dirent entry;

    while (count < max_count && fs_readdir(&dir, &entry) == 0)
    {
        if (entry.name[0] == '\0')
        {
            break; /* End of directory */
        }

        /* Check for .wasm or .aot extension */
        size_t len = strlen(entry.name);
        if ((len > 5 && strcmp(&entry.name[len - 5], ".wasm") == 0) ||
            (len > 4 && strcmp(&entry.name[len - 4], ".aot") == 0))
        {
            /* Extract name without extension */
            const char *dot = strrchr(entry.name, '.');
            size_t name_len = dot ? (size_t)(dot - entry.name) : len;
            if (name_len >= APP_NAME_MAX_LEN)
            {
                name_len = APP_NAME_MAX_LEN - 1;
            }
            strncpy(names[count], entry.name, name_len);
            names[count][name_len] = '\0';
            count++;
        }
    }

    fs_closedir(&dir);
    LOG_INF("Found %d apps in %s", count, path);
    return count;
}

/* ===== Callbacks ===== */

void app_manager_register_state_cb(app_state_change_cb_t callback, void *user_data)
{
    g_state_cb = callback;
    g_state_cb_user = user_data;
}

/* ===== Chunked Install API ===== */

int app_manager_install_begin(const char *name, size_t total_size, app_source_t source)
{
    if (!g_initialized || !name || total_size == 0)
    {
        return -EINVAL;
    }

    if (total_size > CONFIG_AKIRA_APP_MAX_SIZE_KB * 1024)
    {
        return -EFBIG;
    }

    /* Find free session */
    int session = -1;
    for (int i = 0; i < MAX_INSTALL_SESSIONS; i++)
    {
        if (!g_sessions[i].active)
        {
            session = i;
            break;
        }
    }

    if (session < 0)
    {
        LOG_ERR("No free install sessions");
        return -EBUSY;
    }

    /* Allocate buffer */
    g_sessions[session].buffer = akira_malloc_buffer(total_size);
    if (!g_sessions[session].buffer)
    {
        LOG_ERR("Failed to allocate install buffer: %zu", total_size);
        return -ENOMEM;
    }

    strncpy(g_sessions[session].name, name, APP_NAME_MAX_LEN);
    g_sessions[session].total_size = total_size;
    g_sessions[session].received = 0;
    g_sessions[session].source = source;
    g_sessions[session].active = true;

    LOG_INF("Install session %d started: %s (%zu bytes)", session, name, total_size);
    return session;
}

int app_manager_install_chunk(int session, const void *data, size_t len)
{
    if (session < 0 || session >= MAX_INSTALL_SESSIONS)
    {
        return -EINVAL;
    }

    if (!g_sessions[session].active || !data || len == 0)
    {
        return -EINVAL;
    }

    if (g_sessions[session].received + len > g_sessions[session].total_size)
    {
        LOG_ERR("Chunk overflow: %zu + %zu > %zu",
                g_sessions[session].received, len, g_sessions[session].total_size);
        return -ENOSPC;
    }

    memcpy(g_sessions[session].buffer + g_sessions[session].received, data, len);
    g_sessions[session].received += len;

    return 0;
}

int app_manager_install_end(int session, const app_manifest_t *manifest)
{
    if (session < 0 || session >= MAX_INSTALL_SESSIONS)
    {
        return -EINVAL;
    }

    if (!g_sessions[session].active)
    {
        return -EINVAL;
    }

    if (g_sessions[session].received != g_sessions[session].total_size)
    {
        LOG_ERR("Incomplete transfer: %zu != %zu",
                g_sessions[session].received, g_sessions[session].total_size);
        app_manager_install_abort(session);
        return -EAGAIN;
    }

    /* Auto-detect .akpkg (gzip) and dispatch accordingly */
    int ret;
    if (akpkg_is_gzip(g_sessions[session].buffer, g_sessions[session].received))
    {
        LOG_INF("install_end: detected .akpkg, decompressing session %d", session);
        ret = app_manager_install_akpkg(
            g_sessions[session].name, APP_NAME_MAX_LEN,
            g_sessions[session].buffer,
            g_sessions[session].total_size,
            g_sessions[session].source);
    }
    else
    {
        /* Install the app */
        ret = app_manager_install(
            g_sessions[session].name,
            g_sessions[session].buffer,
            g_sessions[session].total_size,
            manifest,
            g_sessions[session].source);
    }

    /* Clean up session */
    akira_free_buffer(g_sessions[session].buffer);
    g_sessions[session].buffer = NULL;
    g_sessions[session].active = false;

    return ret;
}

void app_manager_install_abort(int session)
{
    if (session < 0 || session >= MAX_INSTALL_SESSIONS)
    {
        return;
    }

    if (g_sessions[session].buffer)
    {
        akira_free_buffer(g_sessions[session].buffer);
        g_sessions[session].buffer = NULL;
    }
    g_sessions[session].active = false;

    LOG_INF("Install session %d aborted", session);
}

/* ===== Manifest Helpers ===== */

void app_manifest_init_defaults(app_manifest_t *manifest, const char *name)
{
    if (!manifest)
    {
        return;
    }

    memset(manifest, 0, sizeof(app_manifest_t));

    if (name)
    {
        strncpy(manifest->name, name, APP_NAME_MAX_LEN - 1);
    }
    strncpy(manifest->version, "0.0.0", APP_VERSION_MAX_LEN);
    strncpy(manifest->entry, "_start", sizeof(manifest->entry) - 1);
    manifest->heap_kb = CONFIG_AKIRA_APP_DEFAULT_HEAP_KB;
    manifest->stack_kb = CONFIG_AKIRA_APP_DEFAULT_STACK_KB;
    manifest->restart.enabled = false;
    manifest->restart.max_retries = CONFIG_AKIRA_APP_MAX_RETRIES;
    manifest->restart.delay_ms = CONFIG_AKIRA_APP_RESTART_DELAY_MS;
    manifest->permissions = APP_PERM_NONE;
}

int app_manifest_parse(const char *json, size_t json_len, app_manifest_t *out_manifest)
{
    if (!json || !out_manifest)
    {
        return -EINVAL;
    }

    /* Initialize with defaults */
    app_manifest_init_defaults(out_manifest, NULL);

    /* Use our lightweight JSON helpers (robust against simple manifests) */
    simple_json_get_string(json, json_len, "name", out_manifest->name, APP_NAME_MAX_LEN);
    simple_json_get_string(json, json_len, "version", out_manifest->version, APP_VERSION_MAX_LEN);
    simple_json_get_string(json, json_len, "entry", out_manifest->entry, sizeof(out_manifest->entry));

    int tmp;
    if (simple_json_get_int(json, json_len, "heap_kb", &tmp) == 0) out_manifest->heap_kb = (uint16_t)tmp;
    if (simple_json_get_int(json, json_len, "stack_kb", &tmp) == 0) out_manifest->stack_kb = (uint16_t)tmp;

    /* Capabilities are not parsed here. When the app is loaded, the runtime
     * derives the enforced 64-bit mask from this same JSON (manifest_parser.c);
     * the legacy 16-bit `permissions` field stays 0. */


    LOG_DBG("Parsed manifest: name=%s, version=%s, heap=%dKB, stack=%dKB",
            out_manifest->name, out_manifest->version,
            out_manifest->heap_kb, out_manifest->stack_kb);

    return 0;
}

/* ===== State Helpers ===== */

const char *app_state_to_str(app_state_t state)
{
    switch (state)
    {
    case APP_STATE_NEW:
        return "NEW";
    case APP_STATE_INSTALLED:
        return "INSTALLED";
    case APP_STATE_RUNNING:
        return "RUNNING";
    case APP_STATE_STOPPED:
        return "STOPPED";
    case APP_STATE_ERROR:
        return "ERROR";
    case APP_STATE_FAILED:
        return "FAILED";
    default:
        return "UNKNOWN";
    }
}

const char *app_source_to_str(app_source_t source)
{
    switch (source)
    {
    case APP_SOURCE_HTTP:
        return "HTTP";
    case APP_SOURCE_BLE:
        return "BLE";
    case APP_SOURCE_USB:
        return "USB";
    case APP_SOURCE_SD:
        return "SD";
    case APP_SOURCE_FIRMWARE:
        return "FIRMWARE";
    case APP_SOURCE_MESH:
        return "MESH";
    default:
        return "UNKNOWN";
    }
}

/* ===== Internal Functions ===== */

static int ensure_dirs_exist(void)
{
    /* Use fs_manager to create directories - it handles RAM fallback */
    if(!fs_manager_exists(APPS_DIR)){
        int ret = fs_manager_mkdir(APPS_DIR);
        if (ret < 0 && ret != -EEXIST)
        {
            LOG_WRN("Failed to create %s: %d (using RAM fallback)", APPS_DIR, ret);
            /* Continue anyway - fs_manager will use RAM if no persistent storage */
        }
    }

    return 0;
}

/* The serialized registry is ~110 B per entry, so it lives on the heap: with
 * CONFIG_AKIRA_APP_MAX_INSTALLED=24 a stack copy would be ~2.6 KB on whatever
 * thread installs, starts or restarts an app (HTTP, shell, WASM app threads). */
#define REGISTRY_BUF_SIZE \
    (sizeof(registry_header_t) + CONFIG_AKIRA_APP_MAX_INSTALLED * sizeof(app_entry_t))

static int registry_load_from(uint8_t *buffer);

static int registry_load(void)
{
    uint8_t *buffer = akira_malloc_buffer(REGISTRY_BUF_SIZE);

    if (!buffer)
    {
        return -ENOMEM;
    }
    int ret = registry_load_from(buffer);
    akira_free_buffer(buffer);
    return ret;
}

static int registry_load_from(uint8_t *buffer)
{
    /* Try to read registry using fs_manager (handles RAM fallback) */
    ssize_t read = fs_manager_read_file(REGISTRY_PATH, buffer, REGISTRY_BUF_SIZE);
    if (read < (ssize_t)sizeof(registry_header_t))
    {
        LOG_DBG("No registry found or too small: %zd", read);
        return -ENOENT;
    }

    /* Parse header */
    registry_header_t *header = (registry_header_t *)buffer;

    /* Validate header */
    if (header->magic != REGISTRY_MAGIC || header->version != REGISTRY_VERSION)
    {
        LOG_WRN("Invalid registry header");
        return -EINVAL;
    }

    /* Verify CRC: temporarily zero the crc field, compute, restore */
    if (header->crc != 0)
    {
        uint32_t stored_crc = header->crc;
        header->crc = 0;
        uint32_t computed = crc32_ieee(buffer, read);
        header->crc = stored_crc;
        if (computed != stored_crc)
        {
            LOG_WRN("Registry CRC mismatch (stored=0x%08x computed=0x%08x)", stored_crc, computed);
            return -EIO;
        }
    }

    /* Read entries */
    int count = header->app_count;
    if (count > CONFIG_AKIRA_APP_MAX_INSTALLED)
    {
        count = CONFIG_AKIRA_APP_MAX_INSTALLED;
    }

    size_t expected_size = sizeof(registry_header_t) + count * sizeof(app_entry_t);
    if (read < (ssize_t)expected_size)
    {
        LOG_WRN("Registry file truncated");
        return -EIO;
    }

    memcpy(g_registry, buffer + sizeof(registry_header_t), count * sizeof(app_entry_t));
    g_app_count = count;

    /* Reset runtime state */
    for (int i = 0; i < count; i++)
    {
        g_registry[i].container_id = -1;
        if (g_registry[i].state == APP_STATE_RUNNING)
        {
            g_registry[i].state = APP_STATE_INSTALLED;
        }
    }
    return 0;
}

static int registry_save(void)
{
    /* Build registry buffer (heap: see REGISTRY_BUF_SIZE) */
    uint8_t *buffer = akira_malloc_buffer(REGISTRY_BUF_SIZE);
    size_t offset = 0;

    if (!buffer)
    {
        LOG_ERR("Failed to save registry: out of memory");
        return -ENOMEM;
    }

    /* Entries first, header (with the persisted count) patched in after.
     * SD-source apps are in-memory only and never persisted. */
    uint8_t saved_count = 0;
    offset += sizeof(registry_header_t);
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++)
    {
        if (g_registry[i].name[0] != '\0' &&
            g_registry[i].source != APP_SOURCE_SD)
        {
            memcpy(buffer + offset, &g_registry[i], sizeof(app_entry_t));
            offset += sizeof(app_entry_t);
            saved_count++;
        }
    }

    /* Header with crc=0 placeholder, then the CRC over the entire serialized
     * payload (header crc field = 0) is patched in. */
    registry_header_t header = {
        .magic = REGISTRY_MAGIC,
        .version = REGISTRY_VERSION,
        .app_count = saved_count,
        .reserved = 0,
        .crc = 0,
    };
    memcpy(buffer, &header, sizeof(header));
    uint32_t crc = crc32_ieee(buffer, offset);
    ((registry_header_t *)buffer)->crc = crc;

    /* Save using fs_manager (handles RAM fallback) */
    ssize_t written = fs_manager_write_file(REGISTRY_PATH, buffer, offset);
    akira_free_buffer(buffer);
    if (written < 0)
    {
        LOG_ERR("Failed to save registry: %zd", written);
        return written;
    }

    LOG_DBG("Saved registry (%zu bytes)", offset);
    return 0;
}

static app_entry_t *find_app_by_name(const char *name)
{
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++)
    {
        if (g_registry[i].name[0] != '\0' &&
            strcmp(g_registry[i].name, name) == 0)
        {
            return &g_registry[i];
        }
    }
    return NULL;
}

static app_entry_t *find_free_slot(void)
{
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++)
    {
        if (g_registry[i].name[0] == '\0')
        {
            return &g_registry[i];
        }
    }
    return NULL;
}

static int validate_wasm(const void *binary, size_t size)
{
    if (size < 4)
    {
        return -EINVAL;
    }

    if (!is_valid_wasm_or_aot(binary, size))
    {
        LOG_ERR("Invalid WASM/AOT magic");
        return -EINVAL;
    }

    return 0;
}

static int save_app_binary(const char *name, const void *binary, size_t size)
{
    if (!name) {
        LOG_ERR("INVALID: name is NULL");
        return -EINVAL;
    }
    
    if (!binary) {
        LOG_ERR("INVALID: binary pointer is NULL");
        return -EINVAL;
    }
    
    if (size == 0) {
        LOG_ERR("INVALID: size is zero");
        return -EINVAL;
    }
    
    /* Verify WASM magic bytes */
    const uint8_t *data = (const uint8_t *)binary;
    LOG_INF("First 4 bytes: 0x%02x 0x%02x 0x%02x 0x%02x", data[0], data[1], data[2], data[3]);
    if (is_valid_wasm_or_aot(data, size)) {
        LOG_INF("Valid %s magic", is_aot_binary(data, size) ? "AOT" : "WASM");
    } else {
        LOG_WRN("Invalid WASM/AOT magic number");
    }
    
    /* Find ID for this app */
    app_entry_t *app = find_app_by_name(name);
    uint8_t id = app ? app->id : (g_app_count + 1);

    char path[APP_PATH_MAX_LEN];
    snprintf(path, sizeof(path), "%s/%03d_%s%s", APPS_DIR, id, name,
             binary_ext(binary, size));
    // LOG_INF("Constructed path: %s", path);

    /* Use fs_manager to save (handles RAM fallback) */
    ssize_t written = fs_manager_write_file(path, binary, size);
    if (written < 0)
    {
        LOG_ERR("Failed to save %s: %zd", path, written);
        return written;
    }

    if ((size_t)written != size)
    {
        LOG_ERR("Failed to write app binary: wrote %zd of %zu", written, size);
        return -EIO;
    }

    LOG_INF("Saved app binary: %s (%zu bytes)", path, size);
    return 0;
}

static int delete_app_binary(const char *name)
{
    app_entry_t *app = find_app_by_name(name);
    if (!app)
    {
        return -ENOENT;
    }

    /* Delete the binary (.wasm/.aot), stored manifest and admission record */
    char path[APP_PATH_MAX_LEN];
    static const char *exts[] = {".wasm", ".aot", ".json", ".adm"};
    for (int i = 0; i < ARRAY_SIZE(exts); i++) {
        snprintf(path, sizeof(path), "%s/%03d_%s%s", APPS_DIR, app->id, name, exts[i]);
        int ret = fs_manager_delete_file(path);
        if (ret < 0 && ret != -ENOENT)
        {
            LOG_ERR("Failed to delete %s: %d", path, ret);
            return ret;
        }
    }

    return 0;
}

int app_manager_read_binary(const char *name, void *buf, size_t buf_size)
{
    app_entry_t *app = find_app_by_name(name);
    if (!app) {
        return -ENOENT;
    }
    if (app->xip_slot) {
        /* Its own region of the xip_apps partition, not in LittleFS. */
        size_t want = MIN((size_t)app->size, buf_size);
        int ret = akira_runtime_xip_read((app->xip_slot - 1) * XIP_BLOCK, buf, want);

        return ret ? ret : (int)want;
    }

    /* Path convention differs by source (see app_manager_start): SD apps are
     * read straight off the card by bare name, flash apps are id-prefixed
     * in APPS_DIR. */
    char path[APP_PATH_MAX_LEN];
    static const char *exts[] = {".wasm", ".aot"};
    for (int i = 0; i < 2; i++) {
        if (app->source == APP_SOURCE_SD) {
            snprintf(path, sizeof(path), "%s/%s%s", SD_APPS_DIR, name, exts[i]);
        } else {
            snprintf(path, sizeof(path), "%s/%03d_%s%s", APPS_DIR, app->id, name, exts[i]);
        }
        size_t want = MIN((size_t)app->size, buf_size);
        ssize_t got = fs_manager_read_file(path, buf, want);
        if (got >= 0) {
            return (int)got;
        }
    }
    return -ENOENT;
}

static void set_app_state(app_entry_t *app, app_state_t new_state)
{
    if (!app || app->state == new_state)
    {
        return;
    }

    app_state_t old_state = app->state;
    app->state = new_state;

    LOG_INF("App %s: %s -> %s", app->name,
            app_state_to_str(old_state), app_state_to_str(new_state));

#if defined(CONFIG_AKIRA_CRYSTAL)
    if (old_state == APP_STATE_RUNNING && new_state != APP_STATE_RUNNING)
    {
        akira_seal_app_stopped(app->name); /* THIS TIME grants end with the run */
    }
#endif

    /* Notify callback */
    if (g_state_cb)
    {
        g_state_cb(app->id, old_state, new_state, g_state_cb_user);
    }

    /* Handle crash -> auto-restart */
    if (new_state == APP_STATE_ERROR && app->restart.enabled)
    {
        app->crash_count++;

        if (app->crash_count < app->restart.max_retries)
        {
            LOG_INF("Scheduling auto-restart for %s (attempt %d/%d)",
                    app->name, app->crash_count, app->restart.max_retries);

            strncpy(g_restart_app_name, app->name, APP_NAME_MAX_LEN);
            k_work_schedule(&g_restart_work, K_MSEC(app->restart.delay_ms));
        }
        else
        {
            LOG_ERR("App %s exceeded max restarts (%d), marking as FAILED",
                    app->name, app->restart.max_retries);
            app->state = APP_STATE_FAILED;
        }
    }
}

static void restart_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    if (g_restart_app_name[0] == '\0')
    {
        return;
    }

    LOG_INF("Auto-restarting app: %s", g_restart_app_name);
    app_manager_start(g_restart_app_name);
    g_restart_app_name[0] = '\0';
}

/**
 * @brief Runtime exit callback — called from WASM app thread when it exits.
 *
 * Transitions the registry entry for this slot from RUNNING to STOPPED (clean
 * exit) or ERROR (exception / non-zero exit code).  set_app_state() then
 * handles the auto-restart policy if configured.
 *
 * Called from the WASM app thread (not the shell thread), so the registry
 * mutex is taken here to serialise access.
 *
 * @param slot      Runtime slot index matching app_entry_t::container_id
 * @param exit_code 0 = clean exit, negative = runtime exception / error
 */
static void app_manager_on_runtime_exit(int slot, int exit_code)
{
    char lc_name[APP_NAME_MAX_LEN] = {0};
    int  lc_state = -1;
    int  lc_id = -1;
    bool lc_failed = false;

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++)
    {
        if (g_registry[i].state == APP_STATE_RUNNING &&
            g_registry[i].container_id == slot)
        {
            app_state_t new_state = (exit_code == 0) ? APP_STATE_STOPPED
                                                      : APP_STATE_ERROR;
            /* container_id is no longer valid after exit */
            g_registry[i].container_id = -1;

            /* Snapshot name+state before unlock for post-unlock IPC publish */
            strncpy(lc_name, g_registry[i].name, APP_NAME_MAX_LEN);
            lc_state = (int)new_state;

            lc_id = g_registry[i].id;
            set_app_state(&g_registry[i], new_state);
            /* set_app_state() moves a crash past its restart budget to FAILED. */
            lc_failed = g_registry[i].state == APP_STATE_FAILED;
            registry_save();
            break;
        }
    }

#if defined(CONFIG_AKIRA_SD_XIP)
    /* Also check transient (SD XIP) apps — free the slot on natural exit. */
    {
        transient_entry_t *t = find_transient_by_container((int32_t)slot);
        if (t) {
            free_transient_slot(t);
        }
    }
#endif /* CONFIG_AKIRA_SD_XIP */

    k_mutex_unlock(&g_registry_mutex);

    /* Emit a lifecycle event: a non-zero exit is a crash, zero is a clean stop. */
    if (lc_name[0] != '\0') {
        akira_hooks_emit_app(exit_code != 0 ? AKIRA_HOOK_APP_CRASHED : AKIRA_HOOK_APP_STOPPED,
                             lc_name, lc_id, slot, NULL, exit_code);
        if (lc_failed) {
            akira_hooks_emit_app(AKIRA_HOOK_APP_FAILED, lc_name, lc_id, -1, NULL,
                                 exit_code);
        }
    }

#ifdef CONFIG_AKIRA_WASM_IPC
    if (lc_state >= 0) {
        akira_lc_evt_t ev;
        strncpy(ev.name, lc_name, sizeof(ev.name));
        ev.state = lc_state;
        akira_ipc_publish(AKIRA_LIFECYCLE_TOPIC, &ev, sizeof(ev));
    }
#endif
}

#if defined(CONFIG_AKIRA_SD_XIP)
/* Load an owned binary as a transient app (not in the registry) and start it.
 * `buffer` is consumed on every outcome. */
static int run_transient(const char *name, uint8_t *buffer, size_t size,
                         const char *json, size_t json_len)
{
    /* ---- Load into WAMR ----
     * _owned() hands `buffer` off directly as WAMR's durable binary copy
     * instead of making a second PSRAM copy internally — it is consumed on
     * every outcome, so it must not be freed here. */
    int container_id = akira_runtime_install_with_manifest_owned(
        name, buffer, size, json, json_len);

    if (container_id < 0) {
        LOG_ERR("XIP: failed to load WASM '%s': %d", name, container_id);
        return container_id;
    }

    /* ---- Reserve transient slot ---- */
    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    transient_entry_t *slot = alloc_transient_slot();
    if (!slot) {
        k_mutex_unlock(&g_registry_mutex);
        akira_runtime_destroy(container_id);
        LOG_ERR("XIP: no free transient slots");
        return -ENOSPC;
    }
    strncpy(slot->name, name, APP_NAME_MAX_LEN - 1);
    slot->name[APP_NAME_MAX_LEN - 1] = '\0';
    slot->container_id = container_id;
    slot->state = APP_STATE_STOPPED;
    k_mutex_unlock(&g_registry_mutex);

    /* ---- Start execution ---- */
    int ret = akira_runtime_start(container_id);
    if (ret < 0) {
        k_mutex_lock(&g_registry_mutex, K_FOREVER);
        transient_entry_t *t = find_transient_by_name(name);
        if (t) { free_transient_slot(t); }
        k_mutex_unlock(&g_registry_mutex);
        akira_runtime_destroy(container_id);
        LOG_ERR("XIP: failed to start '%s': %d", name, ret);
        return ret;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    transient_entry_t *running = find_transient_by_name(name);
    if (running) { running->state = APP_STATE_RUNNING; }
    k_mutex_unlock(&g_registry_mutex);

    return 0;
}

/**
 * @brief Run a WASM app directly from SD card without installing it to flash.
 *
 * The app is loaded into PSRAM/RAM and executed transiently.  It does not
 * appear in the persistent registry and is automatically removed from memory
 * when it exits naturally or is stopped with `app stop <name>`.
 *
 * @param name_or_path Bare name ("hello_world"), filename ("hello_world.wasm"),
 *                     or full SD path ("/SD:/apps/hello_world.wasm").
 * @return 0 on success, negative errno on failure.
 *         -EEXIST  : app is already installed (use `app start <name>`)
 *         -EBUSY   : a transient instance of this app is already running
 *         -ENOENT  : binary not found on SD card
 *         -EFBIG   : binary exceeds CONFIG_AKIRA_APP_MAX_SIZE_KB limit
 *         -ENOMEM  : not enough heap to load the binary
 *         -ENOSPC  : no free transient slots (all CONFIG_AKIRA_APP_MAX_RUNNING used)
 */
int app_manager_run_from_sd(const char *name_or_path)
{
    if (!g_initialized || !name_or_path) {
        return -EINVAL;
    }

    /* Marks the SD card busy for the load-only window below — the app has
     * no further SD dependency once akira_runtime_install_with_manifest()
     * returns (it fully parses the binary into WAMR's own memory), so this
     * must be cleared before that call, not held for the app's lifetime. */
    akira_sd_card_set_transfer_active(true);

    char path[APP_PATH_MAX_LEN];
    char name[APP_NAME_MAX_LEN];

    /* ---- Resolve the full SD path ---- */
    if (strncmp(name_or_path, "/SD:", 4) == 0 ||
        strncmp(name_or_path, "/sd:", 4) == 0) {
        /* Full path given — use as-is */
        strncpy(path, name_or_path, sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';

        /* Derive name from filename, strip extension */
        const char *filename = strrchr(path, '/');
        filename = filename ? filename + 1 : path;
        strncpy(name, filename, APP_NAME_MAX_LEN - 1);
        name[APP_NAME_MAX_LEN - 1] = '\0';
        char *ext = strstr(name, ".aot");
        if (!ext) { ext = strstr(name, ".wasm"); }
        if (ext)  { *ext = '\0'; }
    } else {
        /* Bare name or filename — try .aot first, fall back to .wasm */
        /* Strip any extension the caller may have appended */
        strncpy(name, name_or_path, APP_NAME_MAX_LEN - 1);
        name[APP_NAME_MAX_LEN - 1] = '\0';
        char *ext = strstr(name, ".aot");
        if (!ext) { ext = strstr(name, ".wasm"); }
        if (ext)  { *ext = '\0'; }

        snprintf(path, sizeof(path), "/SD:/apps/%s.aot", name);
        if (!fs_manager_exists(path)) {
            snprintf(path, sizeof(path), "/SD:/apps/%s.wasm", name);
        }
    }

    if (!fs_manager_exists(path)) {
        LOG_ERR("SD XIP: app not found on SD: %s", path);
        akira_sd_card_set_transfer_active(false);
        return -ENOENT;
    }

    /* ---- Duplicate check ---- */
    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    if (find_app_by_name(name) != NULL) {
        k_mutex_unlock(&g_registry_mutex);
        LOG_WRN("SD XIP: '%s' is installed — use 'app start %s'", name, name);
        akira_sd_card_set_transfer_active(false);
        return -EEXIST;
    }
    if (find_transient_by_name(name) != NULL) {
        k_mutex_unlock(&g_registry_mutex);
        LOG_WRN("SD XIP: '%s' is already running from SD", name);
        akira_sd_card_set_transfer_active(false);
        return -EBUSY;
    }
    k_mutex_unlock(&g_registry_mutex);

    /* ---- Read binary ---- */
    ssize_t size = fs_manager_get_size(path);
    if (size < 0) {
        LOG_ERR("SD XIP: failed to get size of %s: %zd", path, size);
        akira_sd_card_set_transfer_active(false);
        return (int)size;
    }
    if (size > (ssize_t)(CONFIG_AKIRA_APP_MAX_SIZE_KB * 1024)) {
        LOG_ERR("SD XIP: binary too large (%zd bytes)", size);
        akira_sd_card_set_transfer_active(false);
        return -EFBIG;
    }

    uint8_t *buffer = akira_malloc_buffer((size_t)size);
    if (!buffer) {
        LOG_ERR("SD XIP: failed to allocate %zd bytes", size);
        akira_sd_card_set_transfer_active(false);
        return -ENOMEM;
    }

    ssize_t bytes_read = fs_manager_read_file(path, buffer, (size_t)size);
    if (bytes_read != size) {
        akira_free_buffer(buffer);
        LOG_ERR("SD XIP: read mismatch %zd != %zd", bytes_read, size);
        akira_sd_card_set_transfer_active(false);
        return bytes_read < 0 ? (int)bytes_read : -EIO;
    }
    akira_sd_card_set_transfer_active(false);

    /* An XIP build runs in place from free space in xip_apps: drop the
     * PSRAM copy, so its code takes no PSRAM. */
    if (akira_runtime_is_xip_aot(buffer, (size_t)size)) {
        k_mutex_lock(&g_registry_mutex, K_FOREVER);
        uint8_t *xip = xip_place(buffer, (size_t)size);
        k_mutex_unlock(&g_registry_mutex);

        akira_free_buffer(buffer);
        if (!xip) {
            LOG_ERR("SD XIP: cannot place '%s' in the xip_apps partition", name);
            return -EBUSY;
        }
        buffer = xip;
    }

    /* ---- Optional sidecar JSON manifest ---- */
    char *json = akira_malloc_buffer(512);
    if (!json) {
        akira_free_buffer(buffer);
        return -ENOMEM;
    }
    ssize_t json_len = -1;

    /* Build manifest path: replace extension with .json */
    char json_path[APP_PATH_MAX_LEN];
    const char *dot = strrchr(path, '.');
    if (dot) {
        size_t base_len = (size_t)(dot - path);
        if (base_len + 5 < sizeof(json_path)) {
            memcpy(json_path, path, base_len);
            memcpy(json_path + base_len, ".json", 6);
            if (fs_manager_exists(json_path)) {
                json_len = fs_manager_read_file(json_path, json, 511);
                if (json_len > 0) {
                    json[json_len] = '\0';
                }
            }
        }
    }

    int ret = run_transient(name, buffer, (size_t)size,
                            json_len > 0 ? json : NULL,
                            json_len > 0 ? (size_t)json_len : 0);
    akira_free_buffer(json);
    if (ret < 0) {
        return ret;
    }

    LOG_INF("SD XIP: running '%s' directly from SD card", name);
    return 0;
}
#endif /* CONFIG_AKIRA_SD_XIP */

/* ===== .akpkg install ===== */

/* Upper bound on a package manifest accepted for parsing. Generous on
 * purpose: it is a sanity check against a malformed tar header, not a budget. */
#define AKPKG_MANIFEST_MAX_BYTES 65536u

int app_manager_install_akpkg(char *name, size_t name_size,
                              const uint8_t *pkg, size_t pkg_len,
                              app_source_t source)
{
    if (!g_initialized) {
        return -ENODEV;
    }
    if (!pkg || pkg_len == 0) {
        return -EINVAL;
    }
    if (!akpkg_is_gzip(pkg, pkg_len)) {
        LOG_ERR("akpkg: buffer is not a gzip stream");
        return -EINVAL;
    }

    /* --- Decompress --- */
    /* ISIZE is at the last 4 bytes; for files < 4 GiB this is the exact size. */
    size_t isize = (size_t)pkg[pkg_len - 4]
                 | ((size_t)pkg[pkg_len - 3] << 8)
                 | ((size_t)pkg[pkg_len - 2] << 16)
                 | ((size_t)pkg[pkg_len - 1] << 24);

    if (isize == 0 || isize > 4u * 1024u * 1024u) {
        LOG_ERR("akpkg: implausible ISIZE %zu", isize);
        return -EINVAL;
    }

    uint8_t *tar_buf = akira_malloc_buffer(isize);
    if (!tar_buf) {
        LOG_ERR("akpkg: cannot allocate %zu bytes for decompressed tar", isize);
        return -ENOMEM;
    }

    ssize_t tar_len = akpkg_inflate(pkg, pkg_len, tar_buf, isize);
    if (tar_len < 0) {
        LOG_ERR("akpkg: inflate failed (%zd)", tar_len);
        akira_free_buffer(tar_buf);
        return (int)tar_len;
    }

    /* --- Extract tar entries --- */
    struct akpkg_contents pkgc;

    int ret = akpkg_tar_extract_contents(tar_buf, (size_t)tar_len, &pkgc);
    if (ret) {
        LOG_ERR("akpkg: tar extraction failed (%d)", ret);
        akira_free_buffer(tar_buf);
        return ret;
    }

    LOG_INF("akpkg: wasm=%zu B  manifest=%zu B%s", pkgc.wasm_size, pkgc.manifest_size,
            pkgc.sig_ed25519 || pkgc.sig_mldsa44 ? "  signed" : "");

    /* --- Determine app name (use caller buffer directly) --- */
    if (!name || name_size == 0) {
        akira_free_buffer(tar_buf);
        return -EINVAL;
    }
    if (name[0] == '\0') {
        strncpy(name, "uploaded_app", name_size - 1);
        name[name_size - 1] = '\0';
    }
    /* Alias for readability inside this function */
    char *app_name = name;

    /* --- Parse manifest --- */
    app_manifest_t manifest;
    bool has_manifest = false;

    /* The ceiling only guards against a corrupt tar entry claiming an absurd
     * size: app_manifest_parse() scans by explicit length and the copy comes
     * from the PSRAM-backed allocator. It was 4096, which turned away real
     * manifests (a 5689-byte one hit it). Above the ceiling the package is
     * refused rather than installed with default metadata. */
    if (pkgc.manifest_size >= AKPKG_MANIFEST_MAX_BYTES) {
        LOG_ERR("akpkg manifest too large: %zu bytes (limit %u)", pkgc.manifest_size,
                (unsigned)AKPKG_MANIFEST_MAX_BYTES);
        akira_free_buffer(tar_buf);
        return -EFBIG;
    }
    if (pkgc.manifest_size > 0) {
        /* app_manifest_parse requires a null-terminated string. */
        char *json_copy = akira_malloc_buffer(pkgc.manifest_size + 1u);
        if (!json_copy) {
            LOG_WRN("akpkg: cannot allocate %zu B for manifest — "
                    "installing with defaults", pkgc.manifest_size + 1u);
        } else {
            memcpy(json_copy, pkgc.manifest, pkgc.manifest_size);
            json_copy[pkgc.manifest_size] = '\0';
            if (app_manifest_parse(json_copy, pkgc.manifest_size, &manifest) == 0) {
                has_manifest = true;
                /* Manifest name always takes precedence over the caller-supplied name.
                 * Write back into the caller's buffer so they see the final name. */
                if (manifest.name[0]) {
                    LOG_INF("akpkg: manifest name '%s' overrides '%s'",
                            manifest.name, name);
                    strncpy(name, manifest.name, name_size - 1);
                    name[name_size - 1] = '\0';
                }
            } else {
                LOG_WRN("akpkg: manifest parse failed — installing with defaults");
            }
            akira_free_buffer(json_copy);
        }
    }

    /* --- What the package signatures sign (akira-cli digest()) --- */
    uint8_t digest[32];

    ret = app_compute_package_digest((const uint8_t *)pkgc.manifest, pkgc.manifest_size,
                                     pkgc.wasm, pkgc.wasm_size,
                                     pkgc.model, pkgc.model_size, digest);
    if (ret != 0) {
        akira_free_buffer(tar_buf);
        return ret;
    }

    struct install_extras x = {
        .json = pkgc.manifest,
        .json_len = pkgc.manifest_size,
        .package_digest = digest,
        .sig_ed25519 = pkgc.sig_ed25519,
        .sig_ed25519_len = pkgc.sig_ed25519_size,
        .sig_mldsa44 = pkgc.sig_mldsa44,
        .sig_mldsa44_len = pkgc.sig_mldsa44_size,
    };

    /* --- Admit and install the WASM binary --- */
    int app_id = install_admitted(app_name, pkgc.wasm, pkgc.wasm_size,
                                  has_manifest ? &manifest : NULL, source, &x);

    /* --- Persist raw manifest JSON for app_manager_start() ---
     * These exact bytes are hashed into the admission record. */
    if (app_id > 0 && pkgc.manifest_size > 0) {
        char json_path[APP_PATH_MAX_LEN];
        snprintf(json_path, sizeof(json_path),
                 "%s/%03d_%s.json", APPS_DIR, (uint8_t)app_id, app_name);
        ssize_t written = fs_manager_write_file(json_path, pkgc.manifest,
                                                pkgc.manifest_size);
        if (written < 0) {
            LOG_WRN("akpkg: failed to save manifest JSON to %s (%zd)",
                    json_path, written);
        }
    }

    akira_free_buffer(tar_buf);

    if (app_id > 0) {
        LOG_INF("akpkg: installed '%s' (id=%d, wasm=%zu B)",
                app_name, app_id, pkgc.wasm_size);
    }
    return app_id;
}
/* ===== Public façade (include/akira_apps.h) ===== */

#include <akira_apps.h>

BUILD_ASSERT((int)AKIRA_APP_SOURCE_FLEET == (int)APP_SOURCE_FLEET &&
             (int)AKIRA_APP_SOURCE_MESH == (int)APP_SOURCE_MESH &&
             (int)AKIRA_APP_SOURCE_FIRMWARE == (int)APP_SOURCE_FIRMWARE,
             "enum akira_app_source must match app_source_t");
BUILD_ASSERT((int)AKIRA_APP_STATE_FAILED == (int)APP_STATE_FAILED,
             "enum akira_app_state must match app_state_t");

/* Caller holds g_registry_mutex. */
static void fill_summary(const app_entry_t *app, struct akira_app_summary *out)
{
    struct akira_admission_record rec;

    memset(out, 0, sizeof(*out));
    out->id = app->id;
    out->state = (uint8_t)app->state;
    out->source = (uint8_t)app->source;
    out->crash_count = app->crash_count;
    out->size = app->size;
    strncpy(out->name, app->name, sizeof(out->name) - 1);
    strncpy(out->version, app->version, sizeof(out->version) - 1);
    out->attested = record_load(app->id, app->name, &rec) == 0 && rec.attested;
    if (app->container_id >= 0)
    {
        out->cap_mask = akira_runtime_get_cap_mask(app->container_id);
    }
}

int akira_apps_count(void)
{
    if (!g_initialized)
    {
        return -ENODEV;
    }
    return g_app_count;
}

int akira_apps_list(struct akira_app_summary *out, int max)
{
    if (!g_initialized)
    {
        return -ENODEV;
    }
    if (!out || max <= 0)
    {
        return -EINVAL;
    }

    int n = 0;

    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED && n < max; i++)
    {
        if (g_registry[i].name[0] != '\0')
        {
            fill_summary(&g_registry[i], &out[n++]);
        }
    }
    k_mutex_unlock(&g_registry_mutex);
    return n;
}

int akira_apps_get(const char *name, struct akira_app_summary *out)
{
    if (!g_initialized)
    {
        return -ENODEV;
    }
    if (!name || !out)
    {
        return -EINVAL;
    }

    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    app_entry_t *app = find_app_by_name(name);
    if (app)
    {
        fill_summary(app, out);
    }
    k_mutex_unlock(&g_registry_mutex);
    return app ? 0 : -ENOENT;
}

int akira_apps_install_package(const uint8_t *pkg, size_t len,
                               enum akira_app_source source,
                               char *name_out, size_t name_size)
{
    if (!g_initialized)
    {
        return -ENODEV;
    }
    char local[APP_NAME_MAX_LEN] = "";
    char *name = name_out && name_size > 0 ? name_out : local;
    size_t size = name_out && name_size > 0 ? name_size : sizeof(local);

    name[0] = '\0';
    return app_manager_install_akpkg(name, size, pkg, len, (app_source_t)source);
}

/* The façade reports a missing app manager as -ENODEV (the app manager's own
 * calls fold it into -EINVAL), so callers can tell "not now" from "bad
 * request". */
int akira_apps_start(const char *name)
{
    return g_initialized ? app_manager_start(name) : -ENODEV;
}

int akira_apps_stop(const char *name)
{
    return g_initialized ? app_manager_stop(name) : -ENODEV;
}

int akira_apps_uninstall(const char *name)
{
    return g_initialized ? app_manager_uninstall(name) : -ENODEV;
}

int akira_apps_get_commands(const char *name, char *buf, size_t size)
{
    if (!g_initialized)
    {
        return -ENODEV;
    }
    if (!name || !buf || size < 3)
    {
        return -EINVAL;
    }

    int ret = -ENOENT;

    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    app_entry_t *app = find_app_by_name(name);
    if (app)
    {
        ret = 0;
        if (app->container_id < 0 ||
            akira_runtime_get_commands_json(app->container_id, buf, size) != 0 ||
            buf[0] == '\0')
        {
            strcpy(buf, "[]");
        }
    }
    k_mutex_unlock(&g_registry_mutex);
    return ret;
}

#ifdef CONFIG_AKIRA_WASM_IPC
#include "app_cmd_bridge.h"

struct apps_cmd_reply {
    void *buf;
    size_t size;
    int ret;
};

static void apps_cmd_reply_cb(const char *app_name, const void *reply, size_t reply_len,
                              app_cmd_reply_status_t status, void *user_data)
{
    struct apps_cmd_reply *r = user_data;

    ARG_UNUSED(app_name);
    switch (status)
    {
    case APP_CMD_REPLY_OK:
        if (reply_len > r->size)
        {
            r->ret = -ENOBUFS;
            return;
        }
        if (reply_len > 0)
        {
            memcpy(r->buf, reply, reply_len);
        }
        r->ret = (int)reply_len;
        break;
    case APP_CMD_REPLY_NOT_LISTENING:
        r->ret = -ENOENT;
        break;
    default:
        r->ret = -ETIMEDOUT;
        break;
    }
}
#endif

int akira_apps_send_command(const char *name, const void *cmd, size_t cmd_len,
                            void *reply, size_t reply_size, uint32_t timeout_ms)
{
    if (!g_initialized)
    {
        return -ENODEV;
    }
    if (!name || !name[0] || (!cmd && cmd_len) || (!reply && reply_size))
    {
        return -EINVAL;
    }
    if (cmd_len > AKIRA_APPS_CMD_MAX)
    {
        return -EMSGSIZE;
    }
#ifdef CONFIG_AKIRA_WASM_IPC
    struct apps_cmd_reply r = { reply, reply_size, -ETIMEDOUT };
    /* The bridge invokes the callback before returning on every path except
     * argument errors, so r.ret carries the outcome. */
    int rc = app_cmd_bridge_send(name, cmd, cmd_len, apps_cmd_reply_cb, &r,
                                 K_MSEC(timeout_ms));

    if (rc < 0 && rc != -ENOENT)
    {
        return rc;
    }
    return r.ret;
#else
    return -ENOTSUP;
#endif
}

/* ===== SD .akpkg extraction ===== */

#define MAX_SD_AKPKGS   16
#define AKPKG_MAX_ISIZE (4u * 1024u * 1024u)

int app_manager_extract_sd_akpkgs(const char *dir)
{
    if (!dir) {
        return -EINVAL;
    }

    /* Phase 1: collect .akpkg filenames before touching the directory.
     * Writing/deleting files while an fs_dir_t is open mid-readdir is unsafe
     * on FAT, so we snapshot the names first, then close the handle. */
    struct fs_dir_t d;
    fs_dir_t_init(&d);
    int ret = fs_opendir(&d, dir);
    if (ret < 0) {
        return ret; /* dir absent (no card / no apps dir) — nothing to do */
    }

    /* Heap-allocate the filename scratch list (PSRAM-preferred) rather than a
     * static buffer — DRAM BSS is tight on this target. */
    char (*names)[64] = akira_malloc_buffer(MAX_SD_AKPKGS * 64);
    if (!names) {
        fs_closedir(&d);
        return -ENOMEM;
    }

    int n = 0;
    struct fs_dirent entry;
    while (n < MAX_SD_AKPKGS &&
           fs_readdir(&d, &entry) == 0 && entry.name[0] != '\0') {
        int nl = (int)strlen(entry.name);
        if (entry.type == FS_DIR_ENTRY_FILE &&
            nl >= 7 && strcasecmp(&entry.name[nl - 6], ".akpkg") == 0) {
            strncpy(names[n], entry.name, sizeof(names[0]) - 1);
            names[n][sizeof(names[0]) - 1] = '\0';
            n++;
        }
    }
    fs_closedir(&d);

    /* Phase 2: decompress each archive and write its contents back to the card
     * as plain <base>.wasm/.aot + <base>.json, then delete the archive. */
    int extracted = 0;
    for (int i = 0; i < n; i++) {
        char pkg_path[APP_PATH_MAX_LEN];
        snprintf(pkg_path, sizeof(pkg_path), "%s/%s", dir, names[i]);

        /* base name = filename minus the ".akpkg" suffix */
        char base[64];
        strncpy(base, names[i], sizeof(base) - 1);
        base[sizeof(base) - 1] = '\0';
        base[strlen(base) - 6] = '\0';

        ssize_t pkg_size = fs_manager_get_size(pkg_path);
        if (pkg_size <= 0 || (size_t)pkg_size > AKPKG_MAX_ISIZE) {
            LOG_WRN("akpkg-sd: bad size for %s (%zd)", pkg_path, pkg_size);
            continue;
        }

        uint8_t *pkg = akira_malloc_buffer((size_t)pkg_size);
        if (!pkg) {
            LOG_ERR("akpkg-sd: alloc %zd failed", pkg_size);
            continue;
        }
        if (fs_manager_read_file(pkg_path, pkg, (size_t)pkg_size) != pkg_size) {
            LOG_ERR("akpkg-sd: read failed %s", pkg_path);
            akira_free_buffer(pkg);
            continue;
        }
        if (!akpkg_is_gzip(pkg, (size_t)pkg_size)) {
            LOG_WRN("akpkg-sd: %s not gzip, skipping", pkg_path);
            akira_free_buffer(pkg);
            continue;
        }

        /* Decompressed size from the gzip ISIZE trailer (last 4 bytes, LE). */
        size_t isize = (size_t)pkg[pkg_size - 4]
                     | ((size_t)pkg[pkg_size - 3] << 8)
                     | ((size_t)pkg[pkg_size - 2] << 16)
                     | ((size_t)pkg[pkg_size - 1] << 24);
        if (isize == 0 || isize > AKPKG_MAX_ISIZE) {
            LOG_WRN("akpkg-sd: implausible ISIZE %zu for %s", isize, pkg_path);
            akira_free_buffer(pkg);
            continue;
        }

        uint8_t *tar = akira_malloc_buffer(isize);
        if (!tar) {
            LOG_ERR("akpkg-sd: alloc tar %zu failed", isize);
            akira_free_buffer(pkg);
            continue;
        }
        ssize_t tar_len = akpkg_inflate(pkg, (size_t)pkg_size, tar, isize);
        akira_free_buffer(pkg);
        if (tar_len < 0) {
            LOG_ERR("akpkg-sd: inflate failed %s (%zd)", pkg_path, tar_len);
            akira_free_buffer(tar);
            continue;
        }

        const uint8_t *bin_ptr; size_t bin_size;
        const char    *mf_ptr;  size_t mf_size;
        if (akpkg_tar_extract(tar, (size_t)tar_len,
                              &bin_ptr, &bin_size, &mf_ptr, &mf_size,
                              NULL, NULL, NULL, NULL) != 0) {
            LOG_ERR("akpkg-sd: tar extract failed %s", pkg_path);
            akira_free_buffer(tar);
            continue;
        }

        /* Binary inside the archive may be .wasm or .aot — pick by magic. */
        const char *ext = is_aot_binary(bin_ptr, bin_size) ? ".aot" : ".wasm";
        char bin_path[APP_PATH_MAX_LEN];
        char json_path[APP_PATH_MAX_LEN];
        snprintf(bin_path, sizeof(bin_path), "%s/%s%s", dir, base, ext);
        snprintf(json_path, sizeof(json_path), "%s/%s.json", dir, base);

        ssize_t w1 = fs_manager_write_file(bin_path, bin_ptr, bin_size);
        ssize_t w2 = fs_manager_write_file(json_path, mf_ptr, mf_size);
        akira_free_buffer(tar);

        if (w1 != (ssize_t)bin_size || w2 != (ssize_t)mf_size) {
            LOG_ERR("akpkg-sd: write failed %s (bin %zd, json %zd)", base, w1, w2);
            continue; /* leave archive in place for retry on next scan */
        }

        /* Success — remove the archive so it isn't re-extracted. */
        if (fs_manager_delete_file(pkg_path) < 0) {
            LOG_WRN("akpkg-sd: extracted %s but failed to delete archive", base);
        }
        LOG_INF("akpkg-sd: extracted %s -> %s%s + .json", names[i], base, ext);
        extracted++;
    }

    akira_free_buffer(names);

    if (extracted) {
        LOG_INF("akpkg-sd: %d archive(s) extracted in %s", extracted, dir);
    }
    return extracted;
}

/* ===== SD Registry ===== */

int app_manager_register_sd_apps(void)
{
    if (!g_initialized) {
        return -EINVAL;
    }

    /* Extract any .akpkg archives on the card first so their .wasm/.aot
     * contents are visible to the scan below. */
    app_manager_extract_sd_akpkgs(SD_APPS_DIR);

    struct fs_dir_t dir;
    fs_dir_t_init(&dir);

    int ret = fs_opendir(&dir, SD_APPS_DIR);
    if (ret < 0) {
        LOG_WRN("SD apps dir not accessible: %d", ret);
        return ret;
    }

    int registered = 0;
    struct fs_dirent entry;

    while (fs_readdir(&dir, &entry) == 0 && entry.name[0] != '\0') {
        LOG_INF("SD entry: name=%s type=%d size=%zu", entry.name, entry.type, entry.size);
        int nl = (int)strlen(entry.name);
        bool is_wasm = (nl >= 6 && strcasecmp(&entry.name[nl - 5], ".wasm") == 0);
        bool is_aot  = (nl >= 5 && strcasecmp(&entry.name[nl - 4], ".aot")  == 0);
        if (entry.type != FS_DIR_ENTRY_FILE || (!is_wasm && !is_aot)) {
            continue;
        }

        /* Strip extension to get name */
        char name[APP_NAME_MAX_LEN];
        strncpy(name, entry.name, sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
        char *ext = strrchr(name, '.');
        if (ext) { *ext = '\0'; }

        k_mutex_lock(&g_registry_mutex, K_FOREVER);

        /* Skip if already in registry (flash-installed or already registered) */
        if (find_app_by_name(name) != NULL) {
            k_mutex_unlock(&g_registry_mutex);
            continue;
        }

        app_entry_t *slot = find_free_slot();
        if (!slot) {
            k_mutex_unlock(&g_registry_mutex);
            LOG_WRN("SD register: registry full, skipping %s", name);
            break;
        }

        memset(slot, 0, sizeof(*slot));
        strncpy(slot->name, name, APP_NAME_MAX_LEN - 1);
        slot->source       = APP_SOURCE_SD;
        slot->state        = APP_STATE_INSTALLED;
        slot->size         = (uint32_t)entry.size;
        slot->container_id = -1;
        slot->id           = 0; /* not persisted — no flash ID needed */
        g_app_count++;
        registered++;

        k_mutex_unlock(&g_registry_mutex);
        LOG_INF("SD app registered: %s (%u bytes)", name, (unsigned)entry.size);
    }

    fs_closedir(&dir);
    LOG_INF("SD register: %d app(s) added", registered);
    return registered;
}

int app_manager_resync_sd_apps(void)
{
    if (!g_initialized) {
        return -EINVAL;
    }

    /* Drop idle SD entries whose binary is gone, then pick up new files
     * (register also unpacks any .akpkg). Running apps are left alone. */
    k_mutex_lock(&g_registry_mutex, K_FOREVER);
    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++) {
        if (g_registry[i].name[0] == '\0' ||
            g_registry[i].source != APP_SOURCE_SD ||
            g_registry[i].container_id >= 0) {
            continue;
        }
        char path[96];
        struct fs_dirent st;
        snprintf(path, sizeof(path), "%s/%s.wasm", SD_APPS_DIR, g_registry[i].name);
        bool gone = fs_stat(path, &st) != 0;
        snprintf(path, sizeof(path), "%s/%s.aot", SD_APPS_DIR, g_registry[i].name);
        gone = gone && fs_stat(path, &st) != 0;
        if (gone) {
            LOG_INF("SD app removed: %s", g_registry[i].name);
            memset(&g_registry[i], 0, sizeof(g_registry[i]));
            g_app_count--;
        }
    }
    k_mutex_unlock(&g_registry_mutex);

    return app_manager_register_sd_apps();
}

int app_manager_unregister_sd_apps(void)
{
    if (!g_initialized) {
        return -EINVAL;
    }

    int removed = 0;

    k_mutex_lock(&g_registry_mutex, K_FOREVER);

    for (int i = 0; i < CONFIG_AKIRA_APP_MAX_INSTALLED; i++) {
        if (g_registry[i].name[0] == '\0' ||
            g_registry[i].source != APP_SOURCE_SD) {
            continue;
        }

        /* Stop and destroy if running */
        if (g_registry[i].container_id >= 0) {
            int cid = g_registry[i].container_id;
            g_registry[i].container_id = -1;
            k_mutex_unlock(&g_registry_mutex);
            akira_runtime_stop(cid);
            akira_runtime_destroy(cid);
            k_mutex_lock(&g_registry_mutex, K_FOREVER);
        }

        LOG_INF("SD app unregistered: %s", g_registry[i].name);
        memset(&g_registry[i], 0, sizeof(g_registry[i]));
        g_app_count--;
        removed++;
    }

    k_mutex_unlock(&g_registry_mutex);
    LOG_INF("SD unregister: %d app(s) removed", removed);
    return removed;
}
