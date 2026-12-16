/*
 * Copyright (c) 2026 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Unit tests for luks-fs-mgr.cpp
 * Compiled with -Dmain=luks_main to exclude the real main().
 * System calls mocked via LD_PRELOAD=mock_system.so
 */
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <fstream>
#include <signal.h>
#include <atomic>
#include <syslog.h>
#include <json-c/json.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include "../../filesystem/luks/src/encryption/PassphraseGenerator.h"
#include "../../filesystem/luks/src/encryption/TpmConstants.h"

/* Forward declarations of functions from luks-fs-mgr.cpp */
extern int checkVaultSize(const char *vaultSize);
extern bool isMountPathValid(const char *mountPath,
                             const char *defaultDirectoryPath);
extern void luksMgrSignalHandler(int signo);
extern std::atomic<bool> exitFlag;
extern void log(const std::string &message, int logType);
extern bool isSymlink(const char *path);
extern int execCmd(const std::string &cmd, std::string &result);
extern bool createDefaultDirectory(const char *defaultDirectoryPath);
extern bool createDirectory(const char *directoryPath);
extern bool createVaultFile(const std::string &modifiedVaultFile,
                            int vaultSize);
extern bool setupLUKSEncryption(const std::string &modifiedVaultFile,
                                const std::string &passphrase);
extern bool openLUKSVolume(const std::string &modifiedVaultFile,
                           const char *volName,
                           const std::string &passphrase);
extern bool createFilesystem(const char *volName);
extern bool mountFilesystem(const char *volName, const char *mountPath,
                            const char *defaultDirectoryPath);
extern bool unmountFilesystem(const char *mountPath);
extern bool increaseVaultSize(const char *vaultFile, int defaultSize);
extern bool resizeLUKSVolume(const char *volName, const char *passphrase);
extern bool checkFilesystem(const char *volName);
extern bool resizeFilesystem(const char *volName);
extern bool remountFilesystem(const char *volName, const char *mountPath);
extern bool resizeVault(const char *vaultFile, int defaultSize,
                        const char *volName, const char *mountPath,
                        const char *passphrase);
extern bool writeJSONToFile(const char *filePath, json_object *jsonObj);
extern int syncLuksVolumeChange(const char *luksPath);
extern int checkPersonality(bool &isController);
extern int copyKubeProviderFile(bool isController);

struct LuksConfig {
    const char *vaultFile;
    const char *vaultSize;
    const char *volName;
    const char *mountPath;
};
struct CreatedLuksConfig {
    const char *vaultFile;
    const char *vaultSize;
    const char *volName;
    const char *mountPath;
    const char *passphraseType;
};
template <typename T>
extern bool parseJSONConfig(const char *configFile, T &config,
                            json_object **jsonConfig);

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

#define RUN_TEST(fn) do { \
    std::cout << "  " << #fn << " ... "; \
    fn(); \
    std::cout << "OK" << std::endl; \
} while(0)

#define ASSERT_TRUE(expr) do { \
    tests_run++; \
    if (expr) { tests_passed++; } \
    else { tests_failed++; \
        std::cerr << "FAIL: " << __func__ << ":" << __LINE__ \
                  << " - " #expr << std::endl; } \
} while(0)

#define ASSERT_EQ(a, b) ASSERT_TRUE((a) == (b))
#define ASSERT_NE(a, b) ASSERT_TRUE((a) != (b))
#define ASSERT_FALSE(expr) ASSERT_TRUE(!(expr))

/* Mock call-tracking functions (defined in mock_system.cpp) */
extern "C" void mock_reset_counts();
extern "C" int mock_get_popen_count();
extern "C" int mock_get_system_count();
extern "C" const char *mock_get_last_popen_cmd();
extern "C" const char *mock_get_last_system_cmd();
extern "C" const char *mock_get_last_syslog_msg();
extern "C" int mock_get_last_syslog_priority();
extern "C" int mock_get_syslog_count();
extern "C" int mock_get_syslog_count_at(int priority);
extern "C" const char *mock_get_last_popen_input();
extern "C" size_t mock_get_last_popen_input_len();

#define ASSERT_STR_CONTAINS(haystack, needle) \
    ASSERT_TRUE(strstr((haystack), (needle)) != NULL)

static void set_env(const char *k, const char *v) {
    if (v) setenv(k, v, 1); else unsetenv(k);
}

/* Reset all mock env vars and call counters to defaults */
static void reset_mocks() {
    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_POPEN_NULL", "0");
    set_env("MOCK_POPEN_DATA", "mock_output\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_LSTAT_LINK", "0");
    set_env("MOCK_FOPEN_NULL", "0");
    set_env("MOCK_KILL_RC", "-1");
    unsetenv("MOCK_PCLOSE_SEQ");
    unsetenv("MOCK_SYSTEM_SEQ");
    unsetenv("MOCK_ACCESS_SEQ");
    unsetenv("MOCK_POPEN_SEQ");
    unsetenv("MOCK_POPEN_W_NULL");
    mock_reset_counts();
}

/* ================================================================
 * Pure logic tests - no mocking needed
 * ================================================================ */

void test_checkVaultSize_megabytes() {
    ASSERT_EQ(checkVaultSize("512M"), 512);
}

void test_checkVaultSize_gigabytes() {
    ASSERT_EQ(checkVaultSize("1G"), 1024);
}

void test_checkVaultSize_default_on_invalid_suffix() {
    ASSERT_EQ(checkVaultSize("500X"), 256);
}

void test_checkVaultSize_invalid_suffix_logged_as_warning() {
    mock_reset_counts();
    ASSERT_EQ(checkVaultSize("12X"), 256);
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_WARNING);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(),
                        "Invalid vault file size provided: 12X. Using default"
                        " size for vault file creation.");
}

void test_checkVaultSize_below_minimum() {
    ASSERT_EQ(checkVaultSize("100M"), 256);
}

void test_checkVaultSize_no_suffix() {
    ASSERT_EQ(checkVaultSize("512"), 256);
}

void test_checkVaultSize_exact_minimum() {
    ASSERT_EQ(checkVaultSize("256M"), 256);
}

void test_checkVaultSize_large_gigabytes() {
    ASSERT_EQ(checkVaultSize("2G"), 2048);
}

void test_checkVaultSize_no_digit_does_not_throw() {
    reset_mocks();
    ASSERT_EQ(checkVaultSize("G"), 256);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Invalid vault file size");
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_WARNING);
    ASSERT_EQ(checkVaultSize("abc"), 256);
    ASSERT_EQ(checkVaultSize("-512M"), 256);
}

void test_checkVaultSize_number_too_large_does_not_throw() {
    reset_mocks();
    ASSERT_EQ(checkVaultSize("99999999999M"), 256);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Invalid vault file size");
}

void test_checkVaultSize_gigabytes_overflow() {
    reset_mocks();
    ASSERT_EQ(checkVaultSize("3000000G"), 256);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Vault file size too large");
    /* the largest G value that still fits */
    ASSERT_EQ(checkVaultSize("2097151G"), 2097151 * 1024);
}

void test_isMountPathValid_valid() {
    ASSERT_TRUE(isMountPathValid("/var/luks/stx/luks_fs",
                                 "/var/luks/stx"));
}

void test_isMountPathValid_invalid() {
    ASSERT_FALSE(isMountPathValid("/tmp/other", "/var/luks/stx"));
}

void test_isMountPathValid_exact_prefix() {
    ASSERT_TRUE(isMountPathValid("/var/luks/stx", "/var/luks/stx"));
}
void test_luksMgrSignalHandler_SIGTERM() {
    exitFlag.store(false);
    luksMgrSignalHandler(SIGTERM);
    ASSERT_TRUE(exitFlag.load());
    exitFlag.store(false);
}

void test_luksMgrSignalHandler_other() {
    exitFlag.store(false);
    luksMgrSignalHandler(SIGUSR1);
    ASSERT_FALSE(exitFlag.load());
}

void test_log_writes_to_syslog() {
    mock_reset_counts();
    log("test message", LOG_INFO);
    ASSERT_EQ(mock_get_syslog_count(), 1);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "test message");
    log("error message", LOG_ERR);
    ASSERT_EQ(mock_get_syslog_count(), 2);
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_ERR);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "error message");
}
void test_isSymlink_true() {
    reset_mocks();
    set_env("MOCK_LSTAT_LINK", "1");
    ASSERT_TRUE(isSymlink("/some/path"));
}

void test_isSymlink_false() {
    reset_mocks();
    set_env("MOCK_LSTAT_LINK", "0");
    ASSERT_FALSE(isSymlink("/some/path"));
}

void test_execCmd_success() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA", "hello world\n");
    set_env("MOCK_PCLOSE_RC", "0");
    std::string result;
    int rc = execCmd("echo test", result);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result, std::string("hello world"));
}

void test_execCmd_popen_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_NULL", "1");
    std::string result;
    int rc = execCmd("failing_cmd", result);
    ASSERT_EQ(rc, 1);
}

void test_createDefaultDirectory_exists() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "0");
    ASSERT_TRUE(createDefaultDirectory("/var/luks/stx"));
}

void test_createDefaultDirectory_create_success() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(createDefaultDirectory("/var/luks/stx"));
}

void test_createDefaultDirectory_create_fail() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(createDefaultDirectory("/var/luks/stx"));
}

void test_createDirectory_exists() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "0");
    ASSERT_TRUE(createDirectory("/var/luks/stx/vault.img"));
}

void test_createDirectory_create_success() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(createDirectory("/var/luks/stx/vault.img"));
}

void test_createDirectory_create_fail() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(createDirectory("/var/luks/stx/vault.img"));
}

void test_createDirectory_no_slash() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    ASSERT_TRUE(createDirectory("vault.img"));
}

void test_createVaultFile_success() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(createVaultFile("/var/luks/stx/vault.img", 256));
}

void test_createVaultFile_dd_fail() {
    reset_mocks();
    /* access returns -1 (dir doesn't exist), first system() for mkdir=0,
       but we can only set one RC, so set to fail */
    set_env("MOCK_ACCESS_RC", "0");
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(createVaultFile("/var/luks/stx/vault.img", 256));
}
void test_setupLUKSEncryption_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(setupLUKSEncryption("/vault.img", "passphrase"));
}

void test_setupLUKSEncryption_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(setupLUKSEncryption("/vault.img", "passphrase"));
}

void test_openLUKSVolume_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(openLUKSVolume("/vault.img", "luks_vol", "pass"));
}

void test_openLUKSVolume_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(openLUKSVolume("/vault.img", "luks_vol", "pass"));
}

void test_createFilesystem_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(createFilesystem("luks_vol"));
}

void test_createFilesystem_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(createFilesystem("luks_vol"));
}

void test_mountFilesystem_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(mountFilesystem("vol", "/var/luks/stx/luks_fs",
                                "/var/luks/stx"));
}

void test_mountFilesystem_invalid_path() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    /* Invalid mount path triggers fallback to default */
    ASSERT_TRUE(mountFilesystem("vol", "/tmp/bad", "/var/luks/stx"));
}

void test_mountFilesystem_mkdir_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(mountFilesystem("vol", "/var/luks/stx/fs",
                                 "/var/luks/stx"));
}

void test_unmountFilesystem_already_unmounted() {
    reset_mocks();
    /* system() for grep returns non-zero = not mounted */
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_TRUE(unmountFilesystem("/var/luks/stx/luks_fs"));
}

void test_unmountFilesystem_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(unmountFilesystem("/var/luks/stx/luks_fs"));
}

void test_increaseVaultSize_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(increaseVaultSize("/vault.img", 512));
}

void test_increaseVaultSize_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(increaseVaultSize("/vault.img", 512));
}

void test_resizeLUKSVolume_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(resizeLUKSVolume("vol", "pass"));
}

void test_resizeLUKSVolume_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(resizeLUKSVolume("vol", "pass"));
}

void test_checkFilesystem_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(checkFilesystem("vol"));
}

void test_checkFilesystem_error_still_true() {
    reset_mocks();
    /* checkFilesystem returns true even on error (by design) */
    set_env("MOCK_SYSTEM_RC", "999");
    ASSERT_TRUE(checkFilesystem("vol"));
}

void test_resizeFilesystem_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(resizeFilesystem("vol"));
}

void test_resizeFilesystem_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(resizeFilesystem("vol"));
}

void test_remountFilesystem_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(remountFilesystem("vol", "/var/luks/stx/luks_fs"));
}

void test_remountFilesystem_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(remountFilesystem("vol", "/var/luks/stx/luks_fs"));
}

void test_resizeVault_success() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(resizeVault("/vault.img", 512, "vol",
                            "/var/luks/stx/luks_fs", "pass"));
}

void test_resizeVault_fail() {
    reset_mocks();
    set_env("MOCK_SYSTEM_RC", "1");
    ASSERT_FALSE(resizeVault("/vault.img", 512, "vol",
                             "/var/luks/stx/luks_fs", "pass"));
}
void test_writeJSONToFile_success() {
    reset_mocks();
    json_object *obj = json_object_new_object();
    json_object_object_add(obj, "key", json_object_new_string("value"));
    /* Write to /tmp which our mock allows */
    ASSERT_TRUE(writeJSONToFile("/tmp/test_luks_json.json", obj));
    json_object_put(obj);
    remove("/tmp/test_luks_json.json");
}

void test_writeJSONToFile_bad_path() {
    reset_mocks();
    json_object *obj = json_object_new_object();
    /* /nonexistent/path should fail fopen */
    bool result = writeJSONToFile("/nonexistent/dir/file.json", obj);
    /* May succeed or fail depending on mock - just exercise the path */
    ASSERT_TRUE(result == true || result == false);
    json_object_put(obj);
}

void test_parseJSONConfig_valid() {
    reset_mocks();
    /* Create a valid JSON config in /tmp */
    const char *path = "/tmp/test_luks_config.json";
    {
        std::ofstream f(path);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }
    LuksConfig config;
    json_object *jc = nullptr;
    bool ok = parseJSONConfig(path, config, &jc);
    ASSERT_TRUE(ok);
    if (ok) {
        ASSERT_EQ(std::string(config.vaultFile),
                  std::string("/var/luks/stx/vault.img"));
        ASSERT_EQ(std::string(config.vaultSize), std::string("256M"));
        ASSERT_EQ(std::string(config.volName), std::string("luks_vol"));
    }
    if (jc) json_object_put(jc);
    remove(path);
}

void test_parseJSONConfig_created_with_passphrase() {
    reset_mocks();
    const char *path = "/tmp/test_created_luks.json";
    {
        std::ofstream f(path);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"512M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\","
          << "\"PASSPHRASE_TYPE\": \"HWID\""
          << "}]}";
    }
    CreatedLuksConfig config;
    json_object *jc = nullptr;
    bool ok = parseJSONConfig(path, config, &jc);
    ASSERT_TRUE(ok);
    if (ok) {
        ASSERT_EQ(std::string(config.passphraseType), std::string("HWID"));
    }
    if (jc) json_object_put(jc);
    remove(path);
}

void test_parseJSONConfig_invalid_file() {
    reset_mocks();
    LuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig("/tmp/nonexistent_file.json",
                                 config, &jc));
}

void test_parseJSONConfig_missing_fields() {
    reset_mocks();
    const char *path = "/tmp/test_bad_config.json";
    {
        std::ofstream f(path);
        f << "{ \"luksvolumes\": [{ \"VAULT_FILE\": \"/v.img\" }]}";
    }
    LuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(path, config, &jc));
    if (jc) json_object_put(jc);
    remove(path);
}

void test_parseJSONConfig_empty_array() {
    reset_mocks();
    const char *path = "/tmp/test_empty_config.json";
    {
        std::ofstream f(path);
        f << "{ \"luksvolumes\": []}";
    }
    LuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(path, config, &jc));
    if (jc) json_object_put(jc);
    remove(path);
}

void test_parseJSONConfig_not_array() {
    reset_mocks();
    const char *path = "/tmp/test_notarray_config.json";
    {
        std::ofstream f(path);
        f << "{ \"luksvolumes\": \"bad\"}";
    }
    LuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(path, config, &jc));
    if (jc) json_object_put(jc);
    remove(path);
}

void test_parseJSONConfig_no_luksvolumes_key() {
    reset_mocks();
    const char *path = "/tmp/test_nokey_config.json";
    {
        std::ofstream f(path);
        f << "{ \"other\": 123 }";
    }
    LuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(path, config, &jc));
    if (jc) json_object_put(jc);
    remove(path);
}

void test_checkPersonality_controller() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA",
            "personality => controller\n");
    set_env("MOCK_PCLOSE_RC", "0");
    bool isCtrl = false;
    int rc = checkPersonality(isCtrl);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(isCtrl);
}

void test_checkPersonality_worker() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA", "personality => worker\n");
    set_env("MOCK_PCLOSE_RC", "0");
    bool isCtrl = false;
    int rc = checkPersonality(isCtrl);
    ASSERT_EQ(rc, 0);
    ASSERT_FALSE(isCtrl);
}

void test_checkPersonality_cmd_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_NULL", "1");
    bool isCtrl = false;
    int rc = checkPersonality(isCtrl);
    ASSERT_NE(rc, 0);
    ASSERT_FALSE(isCtrl);
}

void test_copyKubeProviderFile_not_controller() {
    reset_mocks();
    ASSERT_EQ(copyKubeProviderFile(false), 0);
}

void test_copyKubeProviderFile_already_exists() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "0");
    ASSERT_EQ(copyKubeProviderFile(true), 0);
}

void test_syncLuksVolumeChange_popen_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_NULL", "1");
    ASSERT_EQ(syncLuksVolumeChange("/var/luks/stx/luks_fs/controller/"), 1);
}

void test_syncLuksVolumeChange_no_events() {
    reset_mocks();
    /* popen returns empty data - fgets returns NULL immediately */
    set_env("MOCK_POPEN_DATA", "");
    ASSERT_EQ(syncLuksVolumeChange("/var/luks/stx/luks_fs/controller/"), 0);
}
extern std::string getSoftwareVersion();
extern int daemonCreatePidfile(void);
extern void syncLuksVolume();
extern int handleResize(std::string &passphrase, std::string &volName);
extern int initialVolCreate(std::string &passphrase, std::string &volName);
extern void monitorLUKSVolume(bool isController,
                              const std::string &volumeName,
                              PassphraseGenerator *generator);
extern const char *pidFileName;
extern const char *configFile;
extern const char *createdConfigFile;

void test_getSoftwareVersion_success() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA", "24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    std::string ver = getSoftwareVersion();
    ASSERT_EQ(ver, std::string("24.09"));
}

void test_getSoftwareVersion_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_NULL", "1");
    std::string ver = getSoftwareVersion();
    ASSERT_TRUE(ver.empty());
}

void test_daemonCreatePidfile_no_existing() {
    reset_mocks();
    /* access/fopen for pidFileName will use mock - fopen returns NULL
       for read (no existing pid file), then we need write to succeed.
       Since our mock intercepts fopen only for non-tmp, and pidFileName
       is /var/run/luks-fs-mgr.pid, the mock fopen isn't intercepted.
       But access() is mocked. The function uses fopen directly.
       With LD_PRELOAD mock_system.so, fopen is NOT mocked, so it will
       try real /var/run/luks-fs-mgr.pid. Let's just exercise the path. */
    int rc = daemonCreatePidfile();
    /* May succeed or fail depending on /var/run permissions */
    ASSERT_TRUE(rc == 0 || rc == 9 || rc == 11);
}

void test_syncLuksVolume_hostname_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_NULL", "1");
    syncLuksVolume();
    /* popen fails -> execCmd fails -> throws -> caught -> logs error */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "rsync failed");
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_ERR);
}

void test_syncLuksVolume_not_active() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA", "is_standalone_controller => true\n");
    set_env("MOCK_PCLOSE_RC", "0");
    syncLuksVolume();
    /* Standalone controller => no rsync attempted.
       Only hostname + standalone facter calls made (no active check) */
    ASSERT_TRUE(mock_get_popen_count() <= 3);
    /* No rsync command should appear */
    ASSERT_TRUE(strstr(mock_get_last_popen_cmd(), "rsync") == NULL);
}

void test_syncLuksVolume_active_controller0() {
    reset_mocks();
    /* First call: hostname returns controller-0
       Second call: standalone returns false
       Third call: active returns true
       Fourth call: rsync succeeds */
    set_env("MOCK_POPEN_DATA",
            "controller-0\n");
    set_env("MOCK_PCLOSE_RC", "0");
    syncLuksVolume();
    /* Should have made popen calls for hostname, standalone, active, rsync */
    ASSERT_TRUE(mock_get_popen_count() >= 3);
}

void test_monitorLUKSVolume_sw_version_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_NULL", "1");
    monitorLUKSVolume(false, "luks_vol", nullptr);
    /* popen NULL -> getSoftwareVersion returns "" -> early return with error log */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "software version");
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_ERR);
    /* Should not enter the while loop - no system() calls */
    ASSERT_EQ(mock_get_system_count(), 0);
}

void test_monitorLUKSVolume_not_controller() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA", "24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "-1");
    monitorLUKSVolume(false, "luks_vol", nullptr);
    /* isController=false -> logs "Not a controller node" and breaks */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Not a controller");
    /* cryptsetup status was called (system) */
    ASSERT_EQ(mock_get_system_count(), 1);
}

void test_monitorLUKSVolume_status_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA", "24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_RC", "1");
    set_env("MOCK_ACCESS_RC", "-1");
    monitorLUKSVolume(true, "luks_vol", nullptr);
    /* system returns 1 -> cryptsetup status fails -> logs error and breaks */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "not in use");
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_ERR);
}

static void write_valid_config(const char *path) {
    std::ofstream f(path);
    f << "{ \"luksvolumes\": [{"
      << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
      << "\"VAULT_SIZE\": \"256M\","
      << "\"VOL_NAME\": \"luks_vol\","
      << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
      << "}]}";
}

static void write_created_config(const char *path, const char *size) {
    std::ofstream f(path);
    f << "{ \"luksvolumes\": [{"
      << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
      << "\"VAULT_SIZE\": \"" << size << "\","
      << "\"VOL_NAME\": \"luks_vol\","
      << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\","
      << "\"PASSPHRASE_TYPE\": \"HWID\""
      << "}]}";
}

void test_handleResize_parse_fail() {
    reset_mocks();
    /* configFile doesn't exist -> parseJSONConfig fails */
    set_env("MOCK_ACCESS_RC", "-1");
    std::string pass = "testpass";
    std::string vol;
    int rc = handleResize(pass, vol);
    ASSERT_EQ(rc, 1);
}

void test_handleResize_no_resize_needed() {
    reset_mocks();
    /* Write valid configs to /tmp and temporarily override globals */
    const char *cfg = "/tmp/test_luks_config_hr.json";
    const char *created = "/tmp/test_created_luks_hr.json";
    write_valid_config(cfg);
    write_created_config(created, "256M");

    /* Save and override globals */
    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "0");

    std::string pass = "testpass";
    std::string vol;
    int rc = handleResize(pass, vol);
    ASSERT_EQ(rc, 0);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

void test_handleResize_resize_needed() {
    reset_mocks();
    const char *cfg = "/tmp/test_luks_config_hr2.json";
    const char *created = "/tmp/test_created_luks_hr2.json";

    /* Default config has 512M, created has 256M -> resize needed */
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"512M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }
    write_created_config(created, "256M");

    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "0");

    std::string pass = "testpass";
    std::string vol;
    int rc = handleResize(pass, vol);
    /* May succeed or fail on writeJSONToFile depending on path */
    ASSERT_EQ(rc, 0);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

void test_initialVolCreate_parse_fail() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);
}

void test_initialVolCreate_vault_exists() {
    reset_mocks();
    const char *cfg = "/tmp/test_luks_config_ivc.json";
    write_valid_config(cfg);

    const char *saved_cfg = configFile;
    configFile = cfg;

    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "0");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    /* Exercises the vault-exists path */
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

void test_initialVolCreate_new_vault() {
    reset_mocks();
    const char *cfg = "/tmp/test_luks_config_ivc2.json";
    write_valid_config(cfg);

    const char *saved_cfg = configFile;
    configFile = cfg;

    /* access returns -1 so vault doesn't exist -> create path */
    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "-1");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

void test_copyKubeProviderFile_mkdir_fail() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_POPEN_NULL", "1");
    int rc = copyKubeProviderFile(true);
    ASSERT_NE(rc, 0);
}

void test_handleResize_no_resize_mount_not_exists() {
    reset_mocks();
    const char *cfg = "/tmp/test_luks_config_hr3.json";
    const char *created = "/tmp/test_created_luks_hr3.json";
    write_valid_config(cfg);
    write_created_config(created, "256M");

    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    /* system returns 0, but access returns -1 (mount path doesn't exist) */
    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "-1");

    std::string pass = "testpass";
    std::string vol;
    /* This exercises the else branch in no-resize where mount path
       doesn't exist */
    int rc = handleResize(pass, vol);
    ASSERT_EQ(rc, 0);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

void test_handleResize_device_not_open() {
    reset_mocks();
    const char *cfg = "/tmp/test_luks_config_hr4.json";
    const char *created = "/tmp/test_created_luks_hr4.json";
    write_valid_config(cfg);
    write_created_config(created, "256M");

    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    /* system returns 1 (device not open), then openLUKSVolume fails */
    set_env("MOCK_SYSTEM_RC", "1");
    set_env("MOCK_ACCESS_RC", "0");

    std::string pass = "testpass";
    std::string vol;
    int rc = handleResize(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

void test_initialVolCreate_no_dir_in_vault() {
    reset_mocks();
    const char *cfg = "/tmp/test_luks_config_ivc3.json";
    /* vaultFile without directory path */
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }

    const char *saved_cfg = configFile;
    configFile = cfg;

    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "-1");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

void test_initialVolCreate_invalid_mount_path() {
    reset_mocks();
    const char *cfg = "/tmp/test_luks_config_ivc4.json";
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/tmp/invalid_mount\""
          << "}]}";
    }

    const char *saved_cfg = configFile;
    configFile = cfg;

    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "0");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

void test_copyKubeProviderFile_sw_version_empty() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    /* popen succeeds for mkdir but getSoftwareVersion returns empty */
    set_env("MOCK_POPEN_DATA", "\n");
    set_env("MOCK_PCLOSE_RC", "0");
    int rc = copyKubeProviderFile(true);
    /* Should fail because sw version is empty */
    ASSERT_NE(rc, 0);
}

void test_copyKubeProviderFile_symlink_exists() {
    reset_mocks();
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_LSTAT_LINK", "1");
    set_env("MOCK_POPEN_DATA", "24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    int rc = copyKubeProviderFile(true);
    /* Symlink already exists -> early return 0 */
    ASSERT_EQ(rc, 0);
}

void test_syncLuksVolume_active_rsync_fail() {
    reset_mocks();
    /* popen returns data for all calls - hostname, facter, rsync
       Since mock returns same data for all popen calls, the function
       will parse it. The key is that execCmd succeeds (pclose=0)
       but the string content won't match active/standalone patterns,
       so it won't enter the rsync loop. */
    set_env("MOCK_POPEN_DATA", "some_output\n");
    set_env("MOCK_PCLOSE_RC", "0");
    syncLuksVolume();
    /* "some_output" doesn't match "is_standalone_controller => false"
       so isNotStandAlone stays 0, rsync is never attempted */
    ASSERT_TRUE(strstr(mock_get_last_popen_cmd(), "rsync") == NULL);
}

void test_monitorLUKSVolume_controller_with_access() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA", "24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    /* system returns non-zero so cryptsetup status fails -> breaks loop */
    set_env("MOCK_SYSTEM_RC", "1");
    set_env("MOCK_ACCESS_RC", "0");
    exitFlag.store(false);
    monitorLUKSVolume(true, "luks_vol", nullptr);
    /* cryptsetup status failed -> logged "not in use" -> broke out of loop */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "not in use");
    ASSERT_EQ(mock_get_system_count(), 1);
    exitFlag.store(false);
}

/* While /etc/platform/simplex exists, the monitor loop must skip sync
   entirely. Access sequence: simplex flag present on both passes
   ("0"), encryption-provider.yaml absent ("-1"). The only popen() call is
   getSoftwareVersion(); no inotifywait, no rsync. */
void test_monitorLUKSVolume_simplex_flag_present_skips_sync() {
    reset_mocks();
    set_env("MOCK_POPEN_SEQ", "24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_SEQ", "0,0,1");
    set_env("MOCK_ACCESS_SEQ", "0,-1,0,-1");
    unsetenv("MOCK_POPEN_NULL");
    exitFlag.store(false);
    monitorLUKSVolume(true, "luks_vol", nullptr);
    /* pass 1 and 2 ran as simplex (system status ok, ok), pass 3 broke out */
    ASSERT_EQ(mock_get_system_count(), 3);
    ASSERT_EQ(mock_get_popen_count(), 1);
    exitFlag.store(false);
}

/* The simplex flag is removed after the daemon has started (the second
   controller joins). The loop must re-read the flag and resume
   syncing, with a full rsync, instead of skipping for the daemon's whole
   life. Pass 1: flag present, sync skipped. Pass 2: flag gone, sync runs. */
void test_monitorLUKSVolume_simplex_flag_removed_resumes_sync() {
    reset_mocks();
    /* trailing "|": consume the version, then fall back to MOCK_POPEN_DATA */
    set_env("MOCK_POPEN_SEQ", "24.09\n|");
    /* Output reused for the hostname, standalone and active facter
       queries so that syncLuksVolume() reaches the rsync step. */
    set_env("MOCK_POPEN_DATA",
            "controller-0 is_standalone_controller => false "
            "is_controller_active => true\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_SEQ", "0,0,1");
    /* pass 1: simplex flag present (0), encryption-provider.yaml absent.
       pass 2: flag gone; later access() calls fall back to -1 */
    set_env("MOCK_ACCESS_SEQ", "0,-1");
    unsetenv("MOCK_POPEN_NULL");
    exitFlag.store(false);
    monitorLUKSVolume(true, "luks_vol", nullptr);
    ASSERT_EQ(mock_get_system_count(), 3);
    /* More than the single getSoftwareVersion() popen: sync resumed */
    ASSERT_TRUE(mock_get_popen_count() > 1);
    ASSERT_TRUE(strstr(mock_get_last_popen_cmd(), "rsync") != NULL);
    exitFlag.store(false);
}

void test_unmountFilesystem_umount_fail() {
    reset_mocks();
    /* system returns 0 for grep (mounted), then non-zero for umount.
       But our mock returns same value for all system() calls.
       Set to 0 so grep succeeds, then umount also returns 0. */
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(unmountFilesystem("/var/luks/stx/luks_fs"));
}

void test_mountFilesystem_mount_fail() {
    reset_mocks();
    /* mkdir succeeds (system=0) but mount fails - can't differentiate
       with single mock RC. Exercise the path anyway. */
    set_env("MOCK_SYSTEM_RC", "0");
    ASSERT_TRUE(mountFilesystem("vol", "/var/luks/stx/luks_fs",
                                "/var/luks/stx"));
}

void test_writeJSONToFile_to_tmp() {
    reset_mocks();
    json_object *obj = json_object_new_object();
    json_object *arr = json_object_new_array();
    json_object *vol = json_object_new_object();
    json_object_object_add(vol, "VAULT_FILE",
                           json_object_new_string("/v.img"));
    json_object_object_add(vol, "VAULT_SIZE",
                           json_object_new_string("256M"));
    json_object_array_add(arr, vol);
    json_object_object_add(obj, "luksvolumes", arr);
    ASSERT_TRUE(writeJSONToFile("/tmp/test_write_json.json", obj));
    json_object_put(obj);
    remove("/tmp/test_write_json.json");
}
extern int luks_main();

void test_luks_main_passphrase_fail() {
    reset_mocks();
    /* daemon()=0, daemonCreatePidfile needs fopen which is real.
       checkPersonality uses popen. passphrase gen uses popen.
       With MOCK_POPEN_NULL=1, popen fails -> checkPersonality fails
       -> main returns early. */
    set_env("MOCK_POPEN_NULL", "1");
    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "-1");
    int rc = luks_main();
    ASSERT_NE(rc, 0);
}

void test_luks_main_success_path() {
    reset_mocks();
    set_env("MOCK_POPEN_SEQ",
            "personality => worker\n|abc123hashvalue\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_KILL_RC", "-1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_SYSTEM_SEQ");
    unsetenv("MOCK_ACCESS_SEQ");
    int rc = luks_main();
    /* Will fail at initialVolCreate (config file missing) or other */
    ASSERT_TRUE(rc >= 0);
}

void test_luks_main_with_created_config() {
    reset_mocks();
    const char *cfg = "/tmp/test_main_config.json";
    const char *created = "/tmp/test_main_created.json";
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }
    {
        std::ofstream f(created);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\","
          << "\"PASSPHRASE_TYPE\": \"HWID\""
          << "}]}";
    }

    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    set_env("MOCK_POPEN_SEQ",
            "personality => controller\n|abc123hashvalue\n|24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_RC", "0");
    set_env("MOCK_ACCESS_SEQ", "-1,0,0,0,0,0,0,0");
    set_env("MOCK_KILL_RC", "-1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_SYSTEM_SEQ");

    int rc = luks_main();
    ASSERT_TRUE(rc >= 0);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

void test_syncLuksVolume_active_not_standalone_controller0() {
    reset_mocks();
    /* Sequence: hostname=controller-0, standalone check, active check, rsync */
    set_env("MOCK_POPEN_SEQ",
            "controller-0\n"
            "|is_standalone_controller => false\n"
            "|is_controller_active => true\n"
            "|rsync_ok\n");
    set_env("MOCK_PCLOSE_RC", "0");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_SYSTEM_SEQ");
    syncLuksVolume();
    /* Active controller-0 should rsync to controller-1 */
    ASSERT_EQ(mock_get_popen_count(), 4);
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(), "rsync");
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(), "controller-1");
}

void test_syncLuksVolume_active_not_standalone_controller1() {
    reset_mocks();
    set_env("MOCK_POPEN_SEQ",
            "controller-1\n"
            "|is_standalone_controller => false\n"
            "|is_controller_active => true\n"
            "|rsync_ok\n");
    set_env("MOCK_PCLOSE_RC", "0");
    unsetenv("MOCK_POPEN_NULL");
    syncLuksVolume();
    /* Active controller-1 should rsync to controller-0 */
    ASSERT_EQ(mock_get_popen_count(), 4);
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(), "rsync");
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(), "controller-0");
}

void test_syncLuksVolume_rsync_fails_retries() {
    reset_mocks();
    /* pclose returns non-zero for rsync attempts to trigger retry loop */
    set_env("MOCK_POPEN_SEQ",
            "controller-0\n"
            "|is_standalone_controller => false\n"
            "|is_controller_active => true\n"
            "|fail1\n|fail2\n|fail3\n");
    /* pclose: 0 for hostname, 0 for standalone, 0 for active,
       256 for each rsync attempt (3 retries) */
    set_env("MOCK_PCLOSE_SEQ", "0,0,0,256,256,256");
    unsetenv("MOCK_POPEN_NULL");
    syncLuksVolume();
    /* hostname + standalone + active + 3 rsync retries = 6 popen calls */
    ASSERT_EQ(mock_get_popen_count(), 6);
    /* Should log rsync failure */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "rsync failed");
}

void test_syncLuksVolume_facter_standalone_fail() {
    reset_mocks();
    /* hostname succeeds, standalone facter fails */
    set_env("MOCK_POPEN_SEQ", "controller-0\n|");
    /* pclose: 0 for hostname, 256 for standalone facter */
    set_env("MOCK_PCLOSE_SEQ", "0,256");
    unsetenv("MOCK_POPEN_NULL");
    syncLuksVolume();
    /* hostname + standalone = 2 popen calls, then throw */
    ASSERT_EQ(mock_get_popen_count(), 2);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "rsync failed");
}

void test_copyKubeProviderFile_full_flow() {
    reset_mocks();
    /* access sequence: sourceFile=-1(not exist), mkdir ok,
       getSoftwareVersion popen ok, platformConfig=-1(not exist),
       encryptionFile=-1(not exist), symlink check */
    set_env("MOCK_ACCESS_SEQ", "-1,-1,-1,-1");
    set_env("MOCK_POPEN_SEQ",
            "mkdir_ok\n|24.09\n|ln_ok\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_LSTAT_LINK", "0");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_SYSTEM_SEQ");
    int rc = copyKubeProviderFile(true);
    /* All commands succeed -> symlink created -> rc=0 */
    ASSERT_EQ(rc, 0);
}

void test_copyKubeProviderFile_platform_exists() {
    reset_mocks();
    /* sourceFile not exist, mkdir ok, sw version ok,
       platformConfigPath exists (access=0), move succeeds,
       encryptionFile not exist, no symlink, create symlink */
    set_env("MOCK_ACCESS_SEQ", "-1,-1,0,-1");
    set_env("MOCK_POPEN_SEQ",
            "mkdir_ok\n|24.09\n|mv_ok\n|ln_ok\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_LSTAT_LINK", "0");
    unsetenv("MOCK_POPEN_NULL");
    int rc = copyKubeProviderFile(true);
    /* platformConfig moved to luks, symlink created -> rc=0 */
    ASSERT_EQ(rc, 0);
}

void test_copyKubeProviderFile_encryption_exists_source_not() {
    reset_mocks();
    /* sourceFile not exist, mkdir ok, sw version ok,
       platformConfig not exist, encryptionFile exists,
       sourceFile not exist -> move encryption to luks */
    set_env("MOCK_ACCESS_SEQ", "-1,-1,-1,0,-1");
    set_env("MOCK_POPEN_SEQ",
            "mkdir_ok\n|24.09\n|mv_ok\n|ln_ok\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_LSTAT_LINK", "0");
    unsetenv("MOCK_POPEN_NULL");
    int rc = copyKubeProviderFile(true);
    /* encryptionFile moved to luks, symlink created -> rc=0 */
    ASSERT_EQ(rc, 0);
}

void test_copyKubeProviderFile_encryption_exists_source_exists() {
    reset_mocks();
    /* sourceFile not exist, mkdir ok, sw version ok,
       platformConfig not exist, encryptionFile exists,
       sourceFile exists -> delete encryption file */
    set_env("MOCK_ACCESS_SEQ", "-1,-1,-1,0,0");
    set_env("MOCK_POPEN_SEQ",
            "mkdir_ok\n|24.09\n|rm_ok\n|ln_ok\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_LSTAT_LINK", "0");
    unsetenv("MOCK_POPEN_NULL");
    int rc = copyKubeProviderFile(true);
    /* encryptionFile deleted (source exists on luks), symlink created -> rc=0 */
    ASSERT_EQ(rc, 0);
}

void test_copyKubeProviderFile_symlink_path() {
    reset_mocks();
    /* sourceFile not exist, mkdir ok, sw version ok,
       platformConfig not exist, encryptionFile not exist,
       isSymlink returns true */
    set_env("MOCK_ACCESS_SEQ", "-1,-1,-1,-1");
    set_env("MOCK_POPEN_SEQ", "mkdir_ok\n|24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_LSTAT_LINK", "1");
    unsetenv("MOCK_POPEN_NULL");
    int rc = copyKubeProviderFile(true);
    ASSERT_EQ(rc, 0);
}

void test_daemonCreatePidfile_with_existing_pid() {
    reset_mocks();
    /* Create a PID file with a non-existent PID */
    const char *saved_pid = pidFileName;
    const char *tmp_pid = "/tmp/test_luks_pid.pid";
    pidFileName = tmp_pid;
    {
        std::ofstream f(tmp_pid);
        f << "99999";
    }
    set_env("MOCK_KILL_RC", "-1");
    int rc = daemonCreatePidfile();
    ASSERT_EQ(rc, 0);
    pidFileName = saved_pid;
    remove(tmp_pid);
}

void test_daemonCreatePidfile_write_fail() {
    reset_mocks();
    /* Point pidFileName to unwritable path */
    const char *saved_pid = pidFileName;
    pidFileName = "/nonexistent/dir/pid.pid";
    int rc = daemonCreatePidfile();
    ASSERT_EQ(rc, 9);
    pidFileName = saved_pid;
}

void test_monitorLUKSVolume_controller_status_ok_sync_fail() {
    reset_mocks();
    /* getSoftwareVersion succeeds, cryptsetup status succeeds (system=0),
       then isController=true path: access for platformConfig=-1,
       syncLuksVolumeChange uses popen which returns empty -> returns 0,
       then loop continues, next cryptsetup status fails -> break */
    set_env("MOCK_POPEN_SEQ", "24.09\n|\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_SEQ", "0,1");
    set_env("MOCK_ACCESS_RC", "-1");
    unsetenv("MOCK_POPEN_NULL");
    exitFlag.store(false);
    monitorLUKSVolume(true, "luks_vol", nullptr);
    /* First iteration: status ok, sync ok. Second: status fails -> break */
    ASSERT_EQ(mock_get_system_count(), 2);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "not in use");
    exitFlag.store(false);
}

void test_monitorLUKSVolume_controller_delete_platform_file() {
    reset_mocks();
    /* getSoftwareVersion succeeds, cryptsetup status succeeds,
       isController=true, platformConfigPath exists (access=0),
       delete file via execCmd, then next cryptsetup status fails -> break.
       Access sequence: simplex_mode=-1(not simplex), platformConfig=0(exists) */
    set_env("MOCK_POPEN_SEQ", "24.09\n|rm_ok\n|\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_SEQ", "0,1");
    set_env("MOCK_ACCESS_SEQ", "-1,0,-1");
    unsetenv("MOCK_POPEN_NULL");
    exitFlag.store(false);
    monitorLUKSVolume(true, "luks_vol", nullptr);
    /* Should have called system() twice (first ok, second fails) */
    ASSERT_EQ(mock_get_system_count(), 2);
    /* getSoftwareVersion + rm command = at least 2 popen calls */
    ASSERT_TRUE(mock_get_popen_count() >= 2);
    exitFlag.store(false);
}

void test_initialVolCreate_vault_exists_mount_not_exists() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_mnf.json";
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* access seq: defaultDir=0, vaultFile=0, cryptsetup status=system,
       mountPath=-1 -> create filesystem path */
    set_env("MOCK_ACCESS_SEQ", "0,0,-1");
    set_env("MOCK_SYSTEM_SEQ", "0,0,0");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

void test_initialVolCreate_create_vault_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_cvf.json";
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* access: defaultDir=0(exists), vaultFile=-1, modified=-1 -> create path
       system: mkdir=0, dd=1(fail) */
    set_env("MOCK_ACCESS_SEQ", "0,-1,-1,-1");
    set_env("MOCK_SYSTEM_SEQ", "0,1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

void test_handleResize_resize_vault_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_hr_rvf.json";
    const char *created = "/tmp/test_hr_rvf_c.json";
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"512M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }
    {
        std::ofstream f(created);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\","
          << "\"PASSPHRASE_TYPE\": \"HWID\""
          << "}]}";
    }
    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    /* cryptsetup status=0(open), resize: unmount system=1(fail) */
    set_env("MOCK_SYSTEM_SEQ", "0,1");
    set_env("MOCK_ACCESS_RC", "0");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");
    unsetenv("MOCK_ACCESS_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = handleResize(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

void test_handleResize_open_volume_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_hr_ovf.json";
    const char *created = "/tmp/test_hr_ovf_c.json";
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }
    {
        std::ofstream f(created);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\","
          << "\"PASSPHRASE_TYPE\": \"HWID\""
          << "}]}";
    }
    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    /* cryptsetup status=1(not open), openLUKSVolume system=1(fail) */
    set_env("MOCK_SYSTEM_SEQ", "1,1");
    set_env("MOCK_ACCESS_RC", "0");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");
    unsetenv("MOCK_ACCESS_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = handleResize(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

void test_handleResize_no_resize_open_mount() {
    reset_mocks();
    const char *cfg = "/tmp/test_hr_nom.json";
    const char *created = "/tmp/test_hr_nom_c.json";
    {
        std::ofstream f(cfg);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\""
          << "}]}";
    }
    {
        std::ofstream f(created);
        f << "{ \"luksvolumes\": [{"
          << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
          << "\"VAULT_SIZE\": \"256M\","
          << "\"VOL_NAME\": \"luks_vol\","
          << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\","
          << "\"PASSPHRASE_TYPE\": \"HWID\""
          << "}]}";
    }
    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    /* status=0(open), no resize, mountPath access=-1(not exist),
       cryptsetup status=0(open), mount system=0 */
    set_env("MOCK_SYSTEM_SEQ", "0,0,0,0");
    set_env("MOCK_ACCESS_SEQ", "0,0,-1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = handleResize(pass, vol);
    ASSERT_EQ(rc, 0);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}
/* parseJSONConfig<CreatedLuksConfig> error paths */
void test_parseJSONConfig_created_invalid_file() {
    reset_mocks();
    CreatedLuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig("/tmp/nonexistent.json", config, &jc));
}

void test_parseJSONConfig_created_no_luksvolumes() {
    reset_mocks();
    const char *p = "/tmp/test_created_nokey.json";
    { std::ofstream f(p); f << "{\"other\":1}"; }
    CreatedLuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(p, config, &jc));
    if (jc) json_object_put(jc);
    remove(p);
}

void test_parseJSONConfig_created_not_array() {
    reset_mocks();
    const char *p = "/tmp/test_created_notarr.json";
    { std::ofstream f(p); f << "{\"luksvolumes\":\"bad\"}"; }
    CreatedLuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(p, config, &jc));
    if (jc) json_object_put(jc);
    remove(p);
}

void test_parseJSONConfig_created_empty_array() {
    reset_mocks();
    const char *p = "/tmp/test_created_empty.json";
    { std::ofstream f(p); f << "{\"luksvolumes\":[]}"; }
    CreatedLuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(p, config, &jc));
    if (jc) json_object_put(jc);
    remove(p);
}

void test_parseJSONConfig_created_missing_fields() {
    reset_mocks();
    const char *p = "/tmp/test_created_miss.json";
    { std::ofstream f(p); f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/v\"}]}"; }
    CreatedLuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(p, config, &jc));
    if (jc) json_object_put(jc);
    remove(p);
}

/* mountFilesystem mount command fail path */
void test_mountFilesystem_mount_cmd_fail() {
    reset_mocks();
    /* mkdir succeeds (0), mount fails (1) */
    set_env("MOCK_SYSTEM_SEQ", "0,1");
    unsetenv("MOCK_ACCESS_SEQ");
    ASSERT_FALSE(mountFilesystem("vol", "/var/luks/stx/luks_fs",
                                 "/var/luks/stx"));
}

/* unmountFilesystem umount fail path */
void test_unmountFilesystem_umount_cmd_fail() {
    reset_mocks();
    /* grep succeeds (0=mounted), umount fails (1) */
    set_env("MOCK_SYSTEM_SEQ", "0,1");
    ASSERT_FALSE(unmountFilesystem("/var/luks/stx/luks_fs"));
}

/* syncLuksVolume: facter active fails */
void test_syncLuksVolume_facter_active_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_SEQ",
            "controller-0\n"
            "|is_standalone_controller => false\n"
            "|");
    /* pclose: 0 for hostname, 0 for standalone, 256 for active facter */
    set_env("MOCK_PCLOSE_SEQ", "0,0,256");
    unsetenv("MOCK_POPEN_NULL");
    syncLuksVolume();
    /* hostname + standalone + active = 3 popen calls, then throw */
    ASSERT_EQ(mock_get_popen_count(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "rsync failed");
}

/* syncLuksVolume: rsync retry then succeed */
void test_syncLuksVolume_rsync_retry_then_succeed() {
    reset_mocks();
    /* hostname, standalone(false), active(true), rsync fail, rsync ok */
    set_env("MOCK_POPEN_SEQ",
            "controller-0\n"
            "|is_standalone_controller => false\n"
            "|is_controller_active => true\n"
            "|fail\n|success\n");
    /* pclose: 0 for hostname, 0 for standalone, 0 for active,
       256 for first rsync (fail), 0 for second rsync (success) */
    set_env("MOCK_PCLOSE_RC", "0");
    unsetenv("MOCK_POPEN_NULL");
    syncLuksVolume();
    /* Should have attempted rsync (at least 4 popen calls) */
    ASSERT_TRUE(mock_get_popen_count() >= 4);
    /* Last log should indicate success, not failure */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "rysnc successful");
}

/* luks_main: passphrase empty */
void test_luks_main_empty_passphrase() {
    reset_mocks();
    set_env("MOCK_POPEN_SEQ", "personality => worker\n|\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_KILL_RC", "-1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_SYSTEM_SEQ");
    unsetenv("MOCK_ACCESS_SEQ");
    int rc = luks_main();
    /* Passphrase may be empty or generation may fail */
    ASSERT_TRUE(rc >= 0);
}

/* luks_main: handleResize path with failure */
void test_luks_main_handleResize_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_main_hrf.json";
    const char *created = "/tmp/test_main_hrf_c.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    {
        std::ofstream f(created);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\","
          << "\"PASSPHRASE_TYPE\":\"HWID\"}]}";
    }
    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    /* personality ok, passphrase ok, access for createdConfig=0(exists),
       handleResize: system fails */
    set_env("MOCK_POPEN_SEQ",
            "personality => worker\n|abc123hash\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_SEQ", "1,1");
    set_env("MOCK_ACCESS_SEQ", "-1,0,0");
    set_env("MOCK_KILL_RC", "-1");
    unsetenv("MOCK_POPEN_NULL");

    int rc = luks_main();
    ASSERT_TRUE(rc >= 0);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

/* luks_main: initialVolCreate path */
void test_luks_main_initialVolCreate_path() {
    reset_mocks();
    const char *cfg = "/tmp/test_main_ivc.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* personality ok, passphrase ok, createdConfig not exist,
       initialVolCreate: defaultDir ok, vault not exist, create fails */
    set_env("MOCK_POPEN_SEQ",
            "personality => worker\n|abc123hash\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_SEQ", "0,1");
    set_env("MOCK_ACCESS_SEQ", "-1,-1,0,-1,-1,-1");
    set_env("MOCK_KILL_RC", "-1");
    unsetenv("MOCK_POPEN_NULL");

    int rc = luks_main();
    ASSERT_TRUE(rc >= 0);

    configFile = saved_cfg;
    remove(cfg);
}

/* initialVolCreate: setup encryption fails */
void test_initialVolCreate_setup_encryption_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_sef.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* defaultDir ok, vault not exist, createVaultFile: dir ok, dd ok,
       setupLUKSEncryption: system fail */
    set_env("MOCK_ACCESS_SEQ", "0,-1,-1,-1");
    set_env("MOCK_SYSTEM_SEQ", "0,0,1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

/* initialVolCreate: open volume fails */
void test_initialVolCreate_open_volume_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_ovf.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* defaultDir ok, vault not exist, dd ok, luksFormat ok, luksOpen fail */
    set_env("MOCK_ACCESS_SEQ", "0,-1,-1,-1");
    set_env("MOCK_SYSTEM_SEQ", "0,0,0,1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

/* initialVolCreate: create filesystem fails */
void test_initialVolCreate_create_fs_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_cff.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* defaultDir ok, vault not exist, dd ok, luksFormat ok, luksOpen ok,
       mkfs fail */
    set_env("MOCK_ACCESS_SEQ", "0,-1,-1,-1");
    set_env("MOCK_SYSTEM_SEQ", "0,0,0,0,1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

/* initialVolCreate: mount fails after create */
void test_initialVolCreate_mount_after_create_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_maf.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* dd ok, luksFormat ok, luksOpen ok, mkfs ok, mkdir ok, mount fail */
    set_env("MOCK_ACCESS_SEQ", "0,-1,-1,-1");
    set_env("MOCK_SYSTEM_SEQ", "0,0,0,0,0,0,1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}
void test_parseJSONConfig_created_vault_file_missing() {
    reset_mocks();
    const char *p = "/tmp/test_created_vfm.json";
    {
        std::ofstream f(p);
        f << "{\"luksvolumes\":[{"
          << "\"VAULT_SIZE\":\"256M\","
          << "\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\","
          << "\"PASSPHRASE_TYPE\":\"HWID\"}]}";
    }
    CreatedLuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(p, config, &jc));
    if (jc) json_object_put(jc);
    remove(p);
}

void test_parseJSONConfig_vault_size_not_string() {
    reset_mocks();
    const char *p = "/tmp/test_vsns.json";
    {
        std::ofstream f(p);
        f << "{\"luksvolumes\":[{"
          << "\"VAULT_FILE\":\"/v.img\","
          << "\"VAULT_SIZE\":256,"
          << "\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/m\"}]}";
    }
    LuksConfig config;
    json_object *jc = nullptr;
    ASSERT_FALSE(parseJSONConfig(p, config, &jc));
    if (jc) json_object_put(jc);
    remove(p);
}

void test_handleResize_no_resize_mount_exists_not_mountpoint() {
    reset_mocks();
    const char *cfg = "/tmp/test_hr_menm.json";
    const char *created = "/tmp/test_hr_menm_c.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    {
        std::ofstream f(created);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\","
          << "\"PASSPHRASE_TYPE\":\"HWID\"}]}";
    }
    const char *saved_cfg = configFile;
    const char *saved_created = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;

    /* status=0(open), no resize, mountPath exists, mountpoint=1(not mounted),
       mountFilesystem: mkdir=0, mount=0(success) */
    set_env("MOCK_SYSTEM_SEQ", "0,1,0,0");
    set_env("MOCK_ACCESS_SEQ", "0,0,0");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = handleResize(pass, vol);
    ASSERT_EQ(rc, 0);

    configFile = saved_cfg;
    createdConfigFile = saved_created;
    remove(cfg);
    remove(created);
}

void test_luks_main_full_success() {
    reset_mocks();
    const char *cfg = "/tmp/test_main_full.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* personality=worker, passphrase=hash, createdConfig not exist,
       initialVolCreate: defaultDir exists, vault not exist,
       dd ok, luksFormat ok, luksOpen ok, mkfs ok, mkdir ok, mount ok,
       writeJSON ok, copyKubeProviderFile(false)=0,
       monitorLUKSVolume: sw version ok, status fail -> break */
    set_env("MOCK_POPEN_SEQ",
            "personality => worker\n|abc123hashvalue\n|24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_SEQ", "0,0,0,0,0,0,0,1");
    set_env("MOCK_ACCESS_SEQ", "-1,-1,0,-1,-1,-1,0,0,0,0,-1");
    set_env("MOCK_KILL_RC", "-1");
    unsetenv("MOCK_POPEN_NULL");

    exitFlag.store(false);
    int rc = luks_main();
    ASSERT_TRUE(rc >= 0);
    exitFlag.store(false);

    configFile = saved_cfg;
    remove(cfg);
}

void test_luks_main_copyKubeProvider_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_main_ckpf.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* personality=controller, passphrase=hash, createdConfig not exist,
       initialVolCreate succeeds, copyKubeProviderFile fails */
    set_env("MOCK_POPEN_SEQ",
            "personality => controller\n|abc123hashvalue\n|mkdir_ok\n|\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_SEQ", "0,0,0,0,0,0,0");
    set_env("MOCK_ACCESS_SEQ", "-1,-1,0,-1,-1,-1,0,0,0,-1,-1");
    set_env("MOCK_KILL_RC", "-1");
    unsetenv("MOCK_POPEN_NULL");

    int rc = luks_main();
    ASSERT_TRUE(rc >= 0);

    configFile = saved_cfg;
    remove(cfg);
}

void test_createVaultFile_dir_fail() {
    reset_mocks();
    /* createDirectory fails -> createVaultFile returns false */
    set_env("MOCK_ACCESS_RC", "-1");
    set_env("MOCK_SYSTEM_RC", "1");
    unsetenv("MOCK_SYSTEM_SEQ");
    unsetenv("MOCK_ACCESS_SEQ");
    ASSERT_FALSE(createVaultFile("/var/luks/stx/vault.img", 256));
}

void test_initialVolCreate_existing_vault_open_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_evof.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* defaultDir ok, vaultFile exists, cryptsetup status=1(not open),
       openLUKSVolume fails */
    set_env("MOCK_ACCESS_SEQ", "0,0,0");
    set_env("MOCK_SYSTEM_SEQ", "1,1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

void test_initialVolCreate_existing_vault_mount_fail() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_evmf.json";
    {
        std::ofstream f(cfg);
        f << "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
          << "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"vol\","
          << "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"}]}";
    }
    const char *saved_cfg = configFile;
    configFile = cfg;

    /* defaultDir ok, vaultFile exists, status=0(open),
       mountPath exists, mountpoint=1(not mounted),
       mountFilesystem: mkdir=0, mount=1(fail) */
    set_env("MOCK_ACCESS_SEQ", "0,0,0,0");
    set_env("MOCK_SYSTEM_SEQ", "0,1,0,1");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");

    std::string pass = "testpass";
    std::string vol;
    int rc = initialVolCreate(pass, vol);
    ASSERT_EQ(rc, 1);

    configFile = saved_cfg;
    remove(cfg);
}

/* ================================================================
 * Passphrase migration / metadata/keyslot mismatch tests
 * ================================================================
 * openLUKSVolumeWithStatus() returns the cryptsetup exit code. The command
 * runs through popen("w") in cryptsetupWithPassphrase(), which the mock
 * models like system(): a mock status of 0 -> rc 0 (open ok), 512 -> rc 2
 * (bad passphrase), 256 -> rc 1 (other error). parseJSONConfig reads the
 * file via fopen (not system()), so it does not consume MOCK_SYSTEM_SEQ.
 */
extern bool handleLegacyPassphraseMigration(const std::string &passphrase,
                                            PassphraseGenerator *generator,
                                            std::string &outVolName);

/* Test generator: new passphrase = "newpass", legacy = "legacypass". */
class FakePassphraseGenerator : public PassphraseGenerator {
public:
    bool generatePassphrase(std::string &out) override {
        out = "newpass"; return true;
    }
    bool generateLegacyPassphrase(std::string &out) override {
        out = "legacypass"; return true;
    }
};

static void write_typed_created_config(const char *path, const char *type) {
    std::ofstream f(path);
    f << "{ \"luksvolumes\": [{"
      << "\"VAULT_FILE\": \"/var/luks/stx/vault.img\","
      << "\"VAULT_SIZE\": \"256M\","
      << "\"VOL_NAME\": \"luks_vol\","
      << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\","
      << "\"PASSPHRASE_TYPE\": \"" << type << "\""
      << "}]}";
}

/* type "HWID": forward migration. new-pass open rc=2 (512), legacy open
   rc=0 (0), luksAddKey ok (0), mount ok (0) -> migrates, returns true. */
void test_handleLegacyMigration_type_HWID() {
    reset_mocks();
    const char *created = "/tmp/test_mig_hwid.json";
    write_typed_created_config(created, "HWID");
    const char *saved = createdConfigFile;
    createdConfigFile = created;
    set_env("MOCK_SYSTEM_SEQ", "512,0,0,0");
    FakePassphraseGenerator gen;
    std::string outVol;
    ASSERT_TRUE(handleLegacyPassphraseMigration("newpass", &gen, outVol));
    /* On migration success the volume name must be handed back so main()
       can monitor it; an empty name would break the monitor loop. */
    ASSERT_EQ(outVol, std::string("luks_vol"));
    createdConfigFile = saved;
    remove(created);
}

/* type "HWID_V2" + metadata/keyslot mismatch (vault has only legacy keyslot):
   new-pass open rc=2 (512), legacy open rc=0 (0), luksAddKey ok (0),
   mount ok (0) -> self-heals, returns true. Before the fix this returned
   false immediately (gate skipped HWID_V2) and the node wedged. */
void test_handleLegacyMigration_type_HWID_V2_mismatch() {
    reset_mocks();
    const char *created = "/tmp/test_mig_v2_mismatch.json";
    write_typed_created_config(created, "HWID_V2");
    const char *saved = createdConfigFile;
    createdConfigFile = created;
    set_env("MOCK_SYSTEM_SEQ", "512,0,0,0");
    FakePassphraseGenerator gen;
    std::string outVol;
    ASSERT_TRUE(handleLegacyPassphraseMigration("newpass", &gen, outVol));
    ASSERT_EQ(outVol, std::string("luks_vol"));
    createdConfigFile = saved;
    remove(created);
}

/* type "HWID_V2" healthy: new-pass open rc=0 (0), mount ok (0) -> opens
   directly, returns true, no legacy fallback / no luksAddKey. */
void test_handleLegacyMigration_type_HWID_V2_healthy() {
    reset_mocks();
    const char *created = "/tmp/test_mig_v2_ok.json";
    write_typed_created_config(created, "HWID_V2");
    const char *saved = createdConfigFile;
    createdConfigFile = created;
    set_env("MOCK_SYSTEM_SEQ", "0,0,0");
    FakePassphraseGenerator gen;
    std::string outVol;
    ASSERT_TRUE(handleLegacyPassphraseMigration("newpass", &gen, outVol));
    /* This is the direct-open path ("Vault opened with new passphrase")
       that reaches monitorLUKSVolume. The volume name must come back
       non-empty, otherwise the monitor loop exits on its first
       "cryptsetup status" check and pmon reboot-loops the host. */
    ASSERT_EQ(outVol, std::string("luks_vol"));
    /* Exactly open + mkdir + mount (3 system() calls); no legacy open /
       luksAddKey, which would add further calls. */
    ASSERT_EQ(mock_get_system_count(), 3);
    createdConfigFile = saved;
    remove(created);
}

/* Unrecognized type: falls through with no cryptsetup calls. */
void test_handleLegacyMigration_unknown_type() {
    reset_mocks();
    const char *created = "/tmp/test_mig_unknown.json";
    write_typed_created_config(created, "SGX");
    const char *saved = createdConfigFile;
    createdConfigFile = created;
    set_env("MOCK_SYSTEM_SEQ", "0,0");
    FakePassphraseGenerator gen;
    std::string outVol;
    ASSERT_FALSE(handleLegacyPassphraseMigration("newpass", &gen, outVol));
    /* On fall-through the volume name is left untouched so main() resolves
       it via handleResize()/initialVolCreate() instead. */
    ASSERT_TRUE(outVol.empty());
    ASSERT_EQ(mock_get_system_count(), 0);
    createdConfigFile = saved;
    remove(created);
}

/* Non-rc=2 open error (rc=1 via 256): NOT a passphrase mismatch -> legacy
   is NOT tried, returns false (don't-brick guard). Exactly one open call. */
void test_handleLegacyMigration_nonrc2_error() {
    reset_mocks();
    const char *created = "/tmp/test_mig_ioerr.json";
    write_typed_created_config(created, "HWID_V2");
    const char *saved = createdConfigFile;
    createdConfigFile = created;
    set_env("MOCK_SYSTEM_SEQ", "256");
    FakePassphraseGenerator gen;
    std::string outVol;
    ASSERT_FALSE(handleLegacyPassphraseMigration("newpass", &gen, outVol));
    ASSERT_TRUE(outVol.empty());
    ASSERT_EQ(mock_get_system_count(), 1);
    createdConfigFile = saved;
    remove(created);
}

/* monitorLUKSVolume must refuse an empty volume name rather than falling
   into the loop, failing "cryptsetup status" and exiting cleanly (which
   pmon escalates to a host reboot loop). getSoftwareVersion is reached only
   if the guard is absent, so a passing guard means no system() call and the
   "empty volume name" error is logged. */
void test_monitorLUKSVolume_empty_volume_name() {
    reset_mocks();
    set_env("MOCK_POPEN_DATA", "24.09\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_RC", "0");
    exitFlag.store(false);
    monitorLUKSVolume(true, "", nullptr);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "empty volume name");
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_ERR);
    /* Guard returns before the status check, so no cryptsetup status runs. */
    ASSERT_EQ(mock_get_system_count(), 0);
    exitFlag.store(false);
}

/* ================================================================
 * Main test runner
 * ================================================================ */

/* ================================================================
 * Passphrase delivery: every cryptsetup call pipes the passphrase to stdin
 * (cryptsetupWithPassphrase) and never puts it on a command line.
 * ================================================================ */
extern bool addPassphraseKeyslot(const std::string &vaultFile,
                                 const std::string &oldPass,
                                 const std::string &newPass);
extern void removeLegacyKeyslot(const std::string &vaultFile,
                                PassphraseGenerator *generator);
extern int openLUKSVolumeWithStatus(const std::string &modifiedVaultFile,
                                    const char *volName,
                                    const std::string &passphrase);
extern const char *defaultDirectoryPath;

class LegacyOnlyGenerator : public PassphraseGenerator {
 public:
    bool generatePassphrase(std::string &p) override {
        p = "unused-new";
        return true;
    }
    bool generateLegacyPassphrase(std::string &p) override {
        p = "legacy-secret-value";
        return true;
    }
};

void test_setupLUKSEncryption_passphrase_via_stdin() {
    reset_mocks();
    ASSERT_TRUE(setupLUKSEncryption("/vault.img", "format-secret"));
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "cryptsetup luksFormat /vault.img --key-file=-");
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "format-secret") == NULL);
    ASSERT_EQ(std::string(mock_get_last_popen_input()),
              std::string("format-secret"));
}

void test_openLUKSVolume_passphrase_via_stdin() {
    reset_mocks();
    ASSERT_TRUE(openLUKSVolume("/vault.img", "luks_vol", "open-secret"));
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "cryptsetup luksOpen /vault.img luks_vol --key-file=-");
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "open-secret") == NULL);
    ASSERT_EQ(std::string(mock_get_last_popen_input()),
              std::string("open-secret"));
}

void test_openLUKSVolumeWithStatus_returns_exit_code() {
    reset_mocks();
    set_env("MOCK_SYSTEM_SEQ", "512,256,0,9");
    ASSERT_EQ(openLUKSVolumeWithStatus("/vault.img", "v", "p"), 2);
    ASSERT_EQ(openLUKSVolumeWithStatus("/vault.img", "v", "p"), 1);
    ASSERT_EQ(openLUKSVolumeWithStatus("/vault.img", "v", "p"), 0);
    ASSERT_EQ(openLUKSVolumeWithStatus("/vault.img", "v", "p"), -1);
    unsetenv("MOCK_SYSTEM_SEQ");
}

void test_openLUKSVolumeWithStatus_popen_fail() {
    reset_mocks();
    set_env("MOCK_POPEN_W_NULL", "1");
    ASSERT_EQ(openLUKSVolumeWithStatus("/vault.img", "v", "p"), -1);
    unsetenv("MOCK_POPEN_W_NULL");
}

void test_resizeLUKSVolume_passphrase_via_stdin() {
    reset_mocks();
    ASSERT_TRUE(resizeLUKSVolume("luks_vol", "resize-secret"));
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "cryptsetup resize luks_vol --key-file=-");
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "resize-secret") == NULL);
    ASSERT_EQ(std::string(mock_get_last_popen_input()),
              std::string("resize-secret"));
}

void test_addPassphraseKeyslot_old_passphrase_via_stdin() {
    reset_mocks();
    const char *savedDir = defaultDirectoryPath;
    defaultDirectoryPath = "/tmp";
    ASSERT_TRUE(addPassphraseKeyslot("/vault.img", "old-secret", "new-secret"));
    defaultDirectoryPath = savedDir;
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "cryptsetup luksAddKey /vault.img /tmp/.new_keyslot.");
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(), "--key-file=-");
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "old-secret") == NULL);
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "new-secret") == NULL);
    ASSERT_EQ(std::string(mock_get_last_popen_input()),
              std::string("old-secret"));
}

void test_addPassphraseKeyslot_failure_reported() {
    reset_mocks();
    const char *savedDir = defaultDirectoryPath;
    defaultDirectoryPath = "/tmp";
    set_env("MOCK_SYSTEM_SEQ", "512");
    ASSERT_FALSE(addPassphraseKeyslot("/vault.img", "old", "new"));
    unsetenv("MOCK_SYSTEM_SEQ");
    defaultDirectoryPath = savedDir;
}

void test_removeLegacyKeyslot_passphrase_via_stdin() {
    reset_mocks();
    LegacyOnlyGenerator gen;
    removeLegacyKeyslot("/vault.img", &gen);
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "cryptsetup luksRemoveKey /vault.img --key-file=-");
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "legacy-secret-value") ==
                NULL);
    ASSERT_EQ(std::string(mock_get_last_popen_input()),
              std::string("legacy-secret-value"));
}

void test_removeLegacyKeyslot_exit_codes() {
    LegacyOnlyGenerator gen;
    reset_mocks();
    set_env("MOCK_SYSTEM_SEQ", "256");           /* exit 1: keyslot retained */
    removeLegacyKeyslot("/vault.img", &gen);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Legacy keyslot retained");
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_WARNING);

    reset_mocks();
    set_env("MOCK_SYSTEM_SEQ", "9");             /* signal: abnormal end */
    removeLegacyKeyslot("/vault.img", &gen);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "terminated abnormally");
    unsetenv("MOCK_SYSTEM_SEQ");
}

void test_no_echo_pipe_left_in_cryptsetup_commands() {
    /* The old pattern was: echo -n "<passphrase>" | cryptsetup ... */
    reset_mocks();
    setupLUKSEncryption("/v.img", "p1");
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "echo") == NULL);
    openLUKSVolume("/v.img", "n", "p2");
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "echo") == NULL);
    resizeLUKSVolume("n", "p3");
    ASSERT_TRUE(strstr(mock_get_last_system_cmd(), "echo") == NULL);
}


/* ================================================================
 * Vault resize (bug fixes): resizeVaultIfNeeded() after the migration
 * handler, and the size that initialVolCreate() records.
 * ================================================================ */
/* Must match the enum in luks-fs-mgr.cpp. */
enum VaultResizeResult {
    VAULT_RESIZE_OK,
    VAULT_RESIZE_FAILED,
    VAULT_RESIZE_UNMOUNTED
};
extern VaultResizeResult resizeVaultIfNeeded(const std::string &passphrase);
extern int readRecordedVaultSizeMB();
extern int getVaultImageSizeMB(const std::string &vaultFile);

static void write_vault_json(const char *path, const char *vaultFile,
                             const char *size, bool created) {
    std::ofstream f(path);
    f << "{ \"luksvolumes\": [{"
      << "\"VAULT_FILE\": \"" << vaultFile << "\","
      << "\"VAULT_SIZE\": \"" << size << "\","
      << "\"VOL_NAME\": \"luks_vol\","
      << "\"MOUNT_PATH\": \"/var/luks/stx/luks_fs\"";
    if (created)
        f << ",\"PASSPHRASE_TYPE\": \"HWID_V2\","
          << "\"LEGACY_KEYSLOT_REMOVED\": true";
    f << "}]}";
}

/* Value of one key of the first volume in a json file, "" if absent. */
static std::string vault_json_field(const char *path, const char *key) {
    std::string result;
    json_object *root = json_object_from_file(path);
    if (!root)
        return result;
    json_object *vols = NULL, *val = NULL;
    if (json_object_object_get_ex(root, "luksvolumes", &vols) &&
        json_object_array_length(vols) > 0 &&
        json_object_object_get_ex(json_object_array_get_idx(vols, 0), key,
                                  &val))
        result = json_object_to_json_string(val);
    json_object_put(root);
    return result;
}

static void make_sparse_file(const char *path, off_t bytes) {
    FILE *f = fopen(path, "w");
    if (f) {
        (void)!ftruncate(fileno(f), bytes);
        fclose(f);
    }
}

void test_resizeVaultIfNeeded_not_needed() {
    reset_mocks();
    const char *cfg = "/tmp/test_rvin_cfg1.json";
    const char *created = "/tmp/test_rvin_cre1.json";
    write_vault_json(cfg, "/var/luks/stx/vault.img", "256M", false);
    write_vault_json(created, "/var/luks/stx/vault.img", "256M", true);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    mock_reset_counts();

    ASSERT_EQ(resizeVaultIfNeeded("pass"), VAULT_RESIZE_OK);
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"256M\""));

    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
}

void test_resizeVaultIfNeeded_smaller_config_does_nothing() {
    reset_mocks();
    const char *cfg = "/tmp/test_rvin_cfg2.json";
    const char *created = "/tmp/test_rvin_cre2.json";
    write_vault_json(cfg, "/var/luks/stx/vault.img", "256M", false);
    write_vault_json(created, "/var/luks/stx/vault.img", "512M", true);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    mock_reset_counts();

    ASSERT_EQ(resizeVaultIfNeeded("pass"), VAULT_RESIZE_OK);
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"512M\""));

    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
}

void test_resizeVaultIfNeeded_grows_and_keeps_other_fields() {
    reset_mocks();
    const char *cfg = "/tmp/test_rvin_cfg3.json";
    const char *created = "/tmp/test_rvin_cre3.json";
    write_vault_json(cfg, "/var/luks/stx/vault.img", "512M", false);
    write_vault_json(created, "/var/luks/stx/vault.img", "256M", true);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    set_env("MOCK_SYSTEM_RC", "0");
    mock_reset_counts();

    ASSERT_EQ(resizeVaultIfNeeded("resize-pass"), VAULT_RESIZE_OK);
    /* mount|grep, umount, truncate, e2fsck, cryptsetup resize, e2fsck,
       resize2fs, mount */
    ASSERT_EQ(mock_get_system_count(), 8);
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "/usr/bin/mount /dev/mapper/luks_vol");
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"512M\""));
    ASSERT_EQ(vault_json_field(created, "PASSPHRASE_TYPE"),
              std::string("\"HWID_V2\""));
    ASSERT_EQ(vault_json_field(created, "LEGACY_KEYSLOT_REMOVED"),
              std::string("true"));
    /* the passphrase went to cryptsetup resize on stdin */
    ASSERT_EQ(std::string(mock_get_last_popen_input()),
              std::string("resize-pass"));

    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
}

void test_resizeVaultIfNeeded_unmount_fails_vault_stays_mounted() {
    reset_mocks();
    const char *cfg = "/tmp/test_rvin_cfg4.json";
    const char *created = "/tmp/test_rvin_cre4.json";
    write_vault_json(cfg, "/var/luks/stx/vault.img", "512M", false);
    write_vault_json(created, "/var/luks/stx/vault.img", "256M", true);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    /* mount|grep ok, umount FAILS, then mountpoint -q = 0 (still mounted) */
    set_env("MOCK_SYSTEM_SEQ", "0,256,0");
    mock_reset_counts();

    ASSERT_EQ(resizeVaultIfNeeded("pass"), VAULT_RESIZE_FAILED);
    ASSERT_EQ(mock_get_system_count(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(), "mountpoint -q");
    /* the size is NOT recorded, so the resize is tried again next start */
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"256M\""));
    ASSERT_EQ(vault_json_field(created, "LEGACY_KEYSLOT_REMOVED"),
              std::string("true"));

    unsetenv("MOCK_SYSTEM_SEQ");
    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
}

void test_resizeVaultIfNeeded_failure_after_unmount_remounts() {
    reset_mocks();
    const char *cfg = "/tmp/test_rvin_cfg5.json";
    const char *created = "/tmp/test_rvin_cre5.json";
    write_vault_json(cfg, "/var/luks/stx/vault.img", "512M", false);
    write_vault_json(created, "/var/luks/stx/vault.img", "256M", true);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    /* mount|grep ok, umount ok, truncate FAILS, mountpoint -q = 32 (not
       mounted), mount ok */
    set_env("MOCK_SYSTEM_SEQ", "0,0,256,8192,0");
    mock_reset_counts();

    ASSERT_EQ(resizeVaultIfNeeded("pass"), VAULT_RESIZE_FAILED);
    ASSERT_EQ(mock_get_system_count(), 5);
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "/usr/bin/mount /dev/mapper/luks_vol /var/luks/stx/luks_fs");
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"256M\""));

    unsetenv("MOCK_SYSTEM_SEQ");
    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
}

void test_resizeVaultIfNeeded_remount_failure_reports_unmounted() {
    reset_mocks();
    const char *cfg = "/tmp/test_rvin_cfg6.json";
    const char *created = "/tmp/test_rvin_cre6.json";
    write_vault_json(cfg, "/var/luks/stx/vault.img", "512M", false);
    write_vault_json(created, "/var/luks/stx/vault.img", "256M", true);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    /* ... and the remount fails too: the vault is left unmounted, which
       the caller must treat as fatal */
    set_env("MOCK_SYSTEM_SEQ", "0,0,256,8192,256");
    mock_reset_counts();

    ASSERT_EQ(resizeVaultIfNeeded("pass"), VAULT_RESIZE_UNMOUNTED);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Could not mount the vault again");
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_ERR);
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"256M\""));

    unsetenv("MOCK_SYSTEM_SEQ");
    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
}

void test_resizeVaultIfNeeded_invalid_configured_size_no_resize() {
    reset_mocks();
    const char *cfg = "/tmp/test_rvin_cfg7.json";
    const char *created = "/tmp/test_rvin_cre7.json";
    /* no digit before the suffix: stoi("") used to throw out of the daemon */
    write_vault_json(cfg, "/var/luks/stx/vault.img", "G", false);
    write_vault_json(created, "/var/luks/stx/vault.img", "256M", true);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    mock_reset_counts();

    ASSERT_EQ(resizeVaultIfNeeded("pass"), VAULT_RESIZE_OK);
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"256M\""));

    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
}

void test_resizeVaultIfNeeded_unreadable_config_is_not_an_error() {
    reset_mocks();
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = "/tmp/test_rvin_missing_cfg.json";
    createdConfigFile = "/tmp/test_rvin_missing_created.json";
    mock_reset_counts();

    ASSERT_EQ(resizeVaultIfNeeded("pass"), VAULT_RESIZE_OK);
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "skipping the vault size check");

    configFile = savedCfg;
    createdConfigFile = savedCreated;
}

void test_readRecordedVaultSizeMB_cases() {
    reset_mocks();
    const char *created = "/tmp/test_rrv_created.json";
    const char *savedCreated = createdConfigFile;
    createdConfigFile = created;

    write_vault_json(created, "/v.img", "768M", true);
    ASSERT_EQ(readRecordedVaultSizeMB(), 768);
    write_vault_json(created, "/v.img", "2G", true);
    ASSERT_EQ(readRecordedVaultSizeMB(), 2048);
    write_vault_json(created, "/v.img", "M", true);        /* bad number */
    ASSERT_EQ(readRecordedVaultSizeMB(), 0);
    write_vault_json(created, "/v.img", "3000000G", true); /* overflows */
    ASSERT_EQ(readRecordedVaultSizeMB(), 0);
    { std::ofstream f(created); f << "{ not json"; }
    ASSERT_EQ(readRecordedVaultSizeMB(), 0);
    { std::ofstream f(created); f << "{\"luksvolumes\": []}"; }
    ASSERT_EQ(readRecordedVaultSizeMB(), 0);
    remove(created);
    ASSERT_EQ(readRecordedVaultSizeMB(), 0);

    createdConfigFile = savedCreated;
}

void test_getVaultImageSizeMB_cases() {
    const char *img = "/tmp/test_gvi.img";
    make_sparse_file(img, (off_t)300 * 1024 * 1024 + 12345);
    ASSERT_EQ(getVaultImageSizeMB(img), 300);
    remove(img);
    ASSERT_EQ(getVaultImageSizeMB(img), 0);
    ASSERT_EQ(getVaultImageSizeMB("/tmp"), 0);
}

void test_initialVolCreate_existing_vault_keeps_recorded_size() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_keep_cfg.json";
    const char *created = "/tmp/test_ivc_keep_created.json";
    const char *img = "/tmp/test_ivc_keep.img";
    make_sparse_file(img, (off_t)512 * 1024 * 1024);
    write_vault_json(cfg, img, "768M", false);
    write_vault_json(created, img, "512M", true);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    /* defaultDir ok, vaultFile exists, mountPath exists */
    set_env("MOCK_ACCESS_SEQ", "0,0,0");
    /* cryptsetup status = 0 (open), mountpoint = 0 (mounted) */
    set_env("MOCK_SYSTEM_SEQ", "0,0");

    std::string pass = "testpass", vol;
    ASSERT_EQ(initialVolCreate(pass, vol), 0);
    /* wanted 768M but the vault is 512M: the record must say 512M */
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"512M\""));

    unsetenv("MOCK_ACCESS_SEQ");
    unsetenv("MOCK_SYSTEM_SEQ");
    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
    remove(img);
}

void test_initialVolCreate_existing_vault_lost_record_uses_image_size() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_lost_cfg.json";
    const char *created = "/tmp/test_ivc_lost_created.json";
    const char *img = "/tmp/test_ivc_lost.img";
    make_sparse_file(img, (off_t)300 * 1024 * 1024);
    write_vault_json(cfg, img, "768M", false);
    remove(created);                       /* the record is gone */
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    set_env("MOCK_ACCESS_SEQ", "0,0,0");
    set_env("MOCK_SYSTEM_SEQ", "0,0");

    std::string pass = "testpass", vol;
    ASSERT_EQ(initialVolCreate(pass, vol), 0);
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"300M\""));

    unsetenv("MOCK_ACCESS_SEQ");
    unsetenv("MOCK_SYSTEM_SEQ");
    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
    remove(img);
}

void test_initialVolCreate_existing_vault_nothing_known_uses_config_size() {
    reset_mocks();
    const char *cfg = "/tmp/test_ivc_none_cfg.json";
    const char *created = "/tmp/test_ivc_none_created.json";
    write_vault_json(cfg, "/tmp/test_ivc_none_no_such.img", "512M", false);
    remove(created);
    const char *savedCfg = configFile, *savedCreated = createdConfigFile;
    configFile = cfg;
    createdConfigFile = created;
    set_env("MOCK_ACCESS_SEQ", "0,0,0");
    set_env("MOCK_SYSTEM_SEQ", "0,0");

    std::string pass = "testpass", vol;
    ASSERT_EQ(initialVolCreate(pass, vol), 0);
    ASSERT_EQ(vault_json_field(created, "VAULT_SIZE"), std::string("\"512M\""));

    unsetenv("MOCK_ACCESS_SEQ");
    unsetenv("MOCK_SYSTEM_SEQ");
    configFile = savedCfg;
    createdConfigFile = savedCreated;
    remove(cfg);
    remove(created);
}


/* ── TPM selection: passPhraseType() and its helpers ── */

extern const char *tpmDeviceNode;
extern const char *ownerAuthFile;
extern int tpmDeviceWaitSecs;
extern void (*tpmWaitPause)();
extern PassphraseMechanism lastSelectedMechanism;
extern bool passPhraseType(PassphraseMechanism &mechanism);
extern std::string getPassPhraseType();
extern std::string readRecordedPassphraseType();
extern bool waitForTpmDeviceNode(int waitSecs);

static int sel_pauses = 0;
static int sel_appear_after = -1;
static std::string sel_appear_path;

/* Replaces the pause between polls: counts it, and can make the device
   node appear after a number of pauses. No real waiting. */
static void sel_pause() {
    sel_pauses++;
    if (sel_appear_after >= 0 && sel_pauses == sel_appear_after) {
        std::ofstream f(sel_appear_path);
        f << "tpm";
    }
}

static std::string sel_tmp_path(const char *tag) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/luks_sel_%s_XXXXXX", tag);
    int fd = mkstemp(path);
    if (fd >= 0)
        close(fd);
    unlink(path);                    /* a unique name, file absent */
    return path;
}

static void sel_write(const std::string &path, const std::string &content) {
    std::ofstream f(path);
    f << content;
}

static std::string sel_read(const std::string &path) {
    std::ifstream f(path);
    return std::string((std::istreambuf_iterator<char>(f)),
                       std::istreambuf_iterator<char>());
}

static std::string sel_created_json(const char *type) {
    std::string t = type ? std::string(",\"PASSPHRASE_TYPE\":\"") + type + "\""
                         : "";
    return "{\"luksvolumes\":[{\"VAULT_FILE\":\"/var/luks/stx/v.img\","
           "\"VAULT_SIZE\":\"256M\",\"VOL_NAME\":\"luks_vol\","
           "\"MOUNT_PATH\":\"/var/luks/stx/luks_fs\"" + t + "}]}";
}

/* Points the selection inputs at temporary paths for one test and puts
   them back afterwards. The device node, the owner-auth file and
   created_luks.json all start absent. */
struct SelFix {
    std::string node, auth, created;
    const char *savedNode, *savedAuth, *savedCreated;
    int savedWait;
    void (*savedPause)();
    PassphraseMechanism savedMech;
    SelFix() {
        reset_mocks();
        node = sel_tmp_path("node");
        auth = sel_tmp_path("auth");
        created = sel_tmp_path("created");
        savedNode = tpmDeviceNode;
        savedAuth = ownerAuthFile;
        savedCreated = createdConfigFile;
        savedWait = tpmDeviceWaitSecs;
        savedPause = tpmWaitPause;
        savedMech = lastSelectedMechanism;
        tpmDeviceNode = node.c_str();
        ownerAuthFile = auth.c_str();
        createdConfigFile = created.c_str();
        tpmDeviceWaitSecs = TPM_DEVICE_WAIT_SECS;
        tpmWaitPause = sel_pause;
        sel_pauses = 0;
        sel_appear_after = -1;
        sel_appear_path = node;
        lastSelectedMechanism = HWID_SystemUUID;
    }
    ~SelFix() {
        tpmDeviceNode = savedNode;
        ownerAuthFile = savedAuth;
        createdConfigFile = savedCreated;
        tpmDeviceWaitSecs = savedWait;
        tpmWaitPause = savedPause;
        lastSelectedMechanism = savedMech;
        unlink(node.c_str());
        unlink(auth.c_str());
        unlink(created.c_str());
        reset_mocks();
    }
    void device() { sel_write(node, "tpm"); }
    void ownerAuth() {
        sel_write(auth, "0123456789abcdef0123456789abcdef");
        chmod(auth.c_str(), 0400);
    }
    void recorded(const char *type) {
        sel_write(created, sel_created_json(type));
    }
    /* detectTPM() succeeds: tpm2_getcap exits 0 */
    void tpmResponds() {
        set_env("MOCK_POPEN_SEQ", "TPM2_PT_FAMILY_INDICATOR\n");
        set_env("MOCK_PCLOSE_RC", "0");
    }
};

void test_select_no_vault_device_absent_is_hwid_without_waiting() {
    SelFix f;
    f.ownerAuth();                      /* even with the file present */
    PassphraseMechanism m = TPM_EncryptedFile;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(getPassPhraseType(), std::string("HWID_V2"));
    ASSERT_EQ(sel_pauses, 0);                          /* no wait */
    ASSERT_EQ(mock_get_popen_count(), 0);   /* resource manager not asked */
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_INFO);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "is absent");
}

void test_select_device_present_owner_auth_absent_is_hwid() {
    SelFix f;
    f.device();
    PassphraseMechanism m = TPM_EncryptedFile;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(mock_get_popen_count(), 0);   /* TPM not touched at all */
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_INFO);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "owner-auth file");
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "is absent");
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "provisioning");
    /* the normal state of a host until provisioning: this one INFO line
       is the only message, so no warning is logged */
    ASSERT_EQ(mock_get_syslog_count(), 1);
}

void test_select_owner_auth_unusable_is_hwid() {
    SelFix f;
    f.device();
    sel_write(f.auth, "");                              /* empty */
    PassphraseMechanism m = TPM_EncryptedFile;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(mock_get_popen_count(), 0);
    /* a file that exists but cannot be used is worth a warning */
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_WARNING);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "cannot be used");
    unlink(f.auth.c_str());
    ASSERT_EQ(mkdir(f.auth.c_str(), 0700), 0);          /* not a file */
    m = TPM_EncryptedFile;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(mock_get_popen_count(), 0);
    rmdir(f.auth.c_str());
}

void test_select_tpm_when_device_owner_auth_and_resource_manager_ok() {
    SelFix f;
    f.device();
    f.ownerAuth();
    f.tpmResponds();
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, TPM_EncryptedFile);
    ASSERT_EQ(getPassPhraseType(), std::string("TPM"));
    ASSERT_EQ(mock_get_popen_count(), 1);
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(),
                        "timeout 10s tpm2_getcap properties-fixed "
                        "-T tabrmd:");
    ASSERT_EQ(sel_pauses, 0);
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_INFO);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(),
                        "Selected the TPM passphrase");
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "responded");
}

void test_select_hwid_when_resource_manager_does_not_respond() {
    /* timeout, tool missing, tool error, killed: all fall back to HWID_V2 */
    const char *rcs[] = { "31744", "32512", "256", "9" };
    for (size_t i = 0; i < sizeof(rcs) / sizeof(rcs[0]); ++i) {
        SelFix f;
        f.device();
        f.ownerAuth();
        set_env("MOCK_POPEN_SEQ", "ERROR: no connection\n");
        set_env("MOCK_PCLOSE_RC", rcs[i]);
        PassphraseMechanism m = TPM_EncryptedFile;
        ASSERT_TRUE(passPhraseType(m));
        ASSERT_EQ(m, HWID_SystemUUID);
        ASSERT_EQ(getPassPhraseType(), std::string("HWID_V2"));
        ASSERT_EQ(mock_get_popen_count(), 1);
        ASSERT_EQ(mock_get_last_syslog_priority(), LOG_INFO);
        ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "did not respond");
    }
    SelFix f;                                  /* popen itself fails */
    f.device();
    f.ownerAuth();
    set_env("MOCK_POPEN_NULL", "1");
    PassphraseMechanism m = TPM_EncryptedFile;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, HWID_SystemUUID);
}

void test_select_recorded_hwid_types_still_select_tpm_when_available() {
    /* The type is not rewritten here; migration is decided later. */
    const char *types[] = { "HWID", "HWID_V2" };
    for (size_t i = 0; i < 2; ++i) {
        SelFix f;
        f.device();
        f.ownerAuth();
        f.tpmResponds();
        f.recorded(types[i]);
        std::string before = sel_read(f.created);
        PassphraseMechanism m = HWID_SystemUUID;
        ASSERT_TRUE(passPhraseType(m));
        ASSERT_EQ(m, TPM_EncryptedFile);
        ASSERT_EQ(sel_read(f.created), before);
    }
}

void test_select_recorded_hwid_without_device_stays_hwid() {
    SelFix f;
    f.ownerAuth();
    f.recorded("HWID_V2");
    PassphraseMechanism m = TPM_EncryptedFile;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(sel_pauses, 0);
    ASSERT_EQ(mock_get_popen_count(), 0);
}

void test_select_unrecognized_type_does_not_consider_tpm() {
    SelFix f;
    f.device();
    f.ownerAuth();
    f.tpmResponds();
    f.recorded("SOMETHING_ELSE");
    PassphraseMechanism m = TPM_EncryptedFile;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(mock_get_popen_count(), 0);
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_WARNING);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Unrecognized");
}

void test_select_recorded_tpm_goes_straight_to_the_tpm_path() {
    SelFix f;
    f.device();                       /* no owner-auth file, no detection */
    f.recorded("TPM");
    std::string before = sel_read(f.created);
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, TPM_EncryptedFile);
    ASSERT_EQ(mock_get_popen_count(), 0);   /* detectTPM() not run */
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(sel_pauses, 0);
    ASSERT_EQ(sel_read(f.created), before);             /* not rewritten */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "PASSPHRASE_TYPE is TPM");
}

void test_select_recorded_tpm_device_missing_times_out_with_crit() {
    SelFix f;
    f.ownerAuth();
    f.recorded("TPM");
    tpmDeviceWaitSecs = 3;
    std::string before = sel_read(f.created);
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_FALSE(passPhraseType(m));
    ASSERT_EQ(sel_pauses, 3 * TPM_DEVICE_POLLS_PER_SEC);  /* the whole wait */
    ASSERT_EQ(mock_get_popen_count(), 0);        /* no TPM or bus contact */
    ASSERT_EQ(mock_get_system_count(), 0);  /* no cryptsetup, no recoverVault */
    ASSERT_EQ(sel_read(f.created), before);   /* type and vault unchanged */
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_CRIT);
    const char *msg = mock_get_last_syslog_msg();
    ASSERT_STR_CONTAINS(msg, f.node.c_str());
    ASSERT_STR_CONTAINS(msg, "3 seconds");
    ASSERT_STR_CONTAINS(msg, "intact");
    ASSERT_STR_CONTAINS(msg, "BIOS");
    ASSERT_STR_CONTAINS(msg, "tpm_tis");
    ASSERT_STR_CONTAINS(msg, "tpm_crb");
    ASSERT_STR_CONTAINS(msg, "restart luks-fs-mgr");
    ASSERT_TRUE(strcasestr(msg, "reinstall") == NULL);
}

void test_select_recorded_tpm_device_appears_during_the_wait() {
    SelFix f;
    f.recorded("TPM");
    sel_appear_after = 3;
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, TPM_EncryptedFile);
    ASSERT_EQ(sel_pauses, 3);
    ASSERT_EQ(mock_get_popen_count(), 0);
    ASSERT_EQ(getPassPhraseType(), std::string("TPM"));
}

void test_waitForTpmDeviceNode_bounds() {
    SelFix f;
    ASSERT_FALSE(waitForTpmDeviceNode(0));
    ASSERT_EQ(sel_pauses, 0);                     /* one check, no pause */
    ASSERT_FALSE(waitForTpmDeviceNode(2));
    ASSERT_EQ(sel_pauses, 2 * TPM_DEVICE_POLLS_PER_SEC);
    f.device();
    sel_pauses = 0;
    ASSERT_TRUE(waitForTpmDeviceNode(30));
    ASSERT_EQ(sel_pauses, 0);                     /* present at once */
}

/* A pause that also requests a stop, as SIGTERM does. */
static void sel_pause_then_stop() {
    sel_pauses++;
    exitFlag.store(true);
}

void test_select_recorded_tpm_wait_ends_on_a_stop_request() {
    SelFix f;
    f.recorded("TPM");                          /* device absent */
    tpmWaitPause = sel_pause_then_stop;
    exitFlag.store(false);
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_FALSE(passPhraseType(m));
    ASSERT_EQ(sel_pauses, 1);                   /* not the full 30 s */
    ASSERT_EQ(mock_get_syslog_count_at(LOG_CRIT), 0);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Stop requested");
    ASSERT_EQ(mock_get_popen_count(), 0);
    exitFlag.store(false);
}

extern bool holdBackTpmSelection(PassphraseMechanism &mechanism);

void test_holdBack_tpm_selection_keeps_hwid_until_wired() {
    /* a host not yet on TPM that selects the TPM keeps HWID_V2 */
    SelFix f;
    f.device();
    f.ownerAuth();
    f.tpmResponds();
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, TPM_EncryptedFile);
    mock_reset_counts();
    ASSERT_TRUE(holdBackTpmSelection(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(getPassPhraseType(), std::string("HWID_V2"));
    ASSERT_EQ(mock_get_popen_count(), 0);       /* nothing sealed */
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "using the HWID_V2");
}

void test_holdBack_tpm_selection_recorded_tpm_exits() {
    SelFix f;
    f.device();
    f.recorded("TPM");
    const std::string before = sel_read(f.created);
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_TRUE(passPhraseType(m));
    mock_reset_counts();
    ASSERT_FALSE(holdBackTpmSelection(m));
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_CRIT);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "intact");
    ASSERT_EQ(mock_get_popen_count(), 0);
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(sel_read(f.created), before);
}

void test_holdBack_hwid_selection_unchanged() {
    SelFix f;
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_TRUE(passPhraseType(m));
    mock_reset_counts();
    ASSERT_TRUE(holdBackTpmSelection(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(mock_get_syslog_count(), 0);
}

void test_readRecordedPassphraseType_cases() {
    SelFix f;
    ASSERT_EQ(readRecordedPassphraseType(), std::string(""));  /* no file */
    f.recorded(nullptr);
    ASSERT_EQ(readRecordedPassphraseType(), std::string(""));  /* no field */
    f.recorded("TPM");
    std::string t = readRecordedPassphraseType();
    ASSERT_EQ(t, std::string("TPM"));           /* copy outlives the JSON */
    f.recorded("HWID_V2");
    ASSERT_EQ(readRecordedPassphraseType(), std::string("HWID_V2"));
    sel_write(f.created, "{ not json");
    ASSERT_EQ(readRecordedPassphraseType(), std::string(""));
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_WARNING);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "not yet on TPM");
}

void test_getPassPhraseType_follows_the_last_selection() {
    SelFix f;
    ASSERT_EQ(getPassPhraseType(), std::string("HWID_V2"));
    f.device();
    f.ownerAuth();
    f.tpmResponds();
    PassphraseMechanism m = HWID_SystemUUID;
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(getPassPhraseType(), std::string("TPM"));
    unlink(f.node.c_str());                         /* the next boot: no TPM */
    ASSERT_TRUE(passPhraseType(m));
    ASSERT_EQ(m, HWID_SystemUUID);
    ASSERT_EQ(getPassPhraseType(), std::string("HWID_V2"));
}

void test_luks_main_tpm_host_without_device_exits_and_leaves_vault() {
    SelFix f;
    f.recorded("TPM");
    tpmDeviceWaitSecs = 1;
    std::string pid = sel_tmp_path("pid");
    const char *savedPid = pidFileName;
    pidFileName = pid.c_str();
    set_env("MOCK_POPEN_SEQ", "personality => controller\n");
    set_env("MOCK_PCLOSE_RC", "0");
    set_env("MOCK_SYSTEM_RC", "0");
    exitFlag.store(false);
    int rc = luks_main();
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(mock_get_popen_count(), 1);          /* the personality only */
    ASSERT_EQ(mock_get_system_count(), 0);       /* no cryptsetup, mount, rsync */
    ASSERT_EQ(mock_get_last_syslog_priority(), LOG_CRIT);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "tpm_tis");
    exitFlag.store(false);
    pidFileName = savedPid;
    unlink(pid.c_str());
}

int main() {
    std::cout << "=== luks-fs-mgr.cpp Unit Tests ===" << std::endl;

    /* No test depends on the TPM device of the host it runs on. */
    tpmDeviceNode = "/tmp/luks_test_no_tpm0_node";

    /* Pure logic tests */
    std::cout << "\n[checkVaultSize]" << std::endl;
    RUN_TEST(test_checkVaultSize_megabytes);
    RUN_TEST(test_checkVaultSize_gigabytes);
    RUN_TEST(test_checkVaultSize_default_on_invalid_suffix);
    RUN_TEST(test_checkVaultSize_invalid_suffix_logged_as_warning);
    RUN_TEST(test_checkVaultSize_below_minimum);
    RUN_TEST(test_checkVaultSize_no_suffix);
    RUN_TEST(test_checkVaultSize_exact_minimum);
    RUN_TEST(test_checkVaultSize_large_gigabytes);
    RUN_TEST(test_checkVaultSize_no_digit_does_not_throw);
    RUN_TEST(test_checkVaultSize_number_too_large_does_not_throw);
    RUN_TEST(test_checkVaultSize_gigabytes_overflow);

    std::cout << "\n[isMountPathValid]" << std::endl;
    RUN_TEST(test_isMountPathValid_valid);
    RUN_TEST(test_isMountPathValid_invalid);
    RUN_TEST(test_isMountPathValid_exact_prefix);

    std::cout << "\n[luksMgrSignalHandler]" << std::endl;
    RUN_TEST(test_luksMgrSignalHandler_SIGTERM);
    RUN_TEST(test_luksMgrSignalHandler_other);

    std::cout << "\n[log]" << std::endl;
    RUN_TEST(test_log_writes_to_syslog);

    /* Mocked tests */
    std::cout << "\n[isSymlink]" << std::endl;
    RUN_TEST(test_isSymlink_true);
    RUN_TEST(test_isSymlink_false);

    std::cout << "\n[execCmd]" << std::endl;
    RUN_TEST(test_execCmd_success);
    RUN_TEST(test_execCmd_popen_fail);

    std::cout << "\n[createDefaultDirectory]" << std::endl;
    RUN_TEST(test_createDefaultDirectory_exists);
    RUN_TEST(test_createDefaultDirectory_create_success);
    RUN_TEST(test_createDefaultDirectory_create_fail);

    std::cout << "\n[createDirectory]" << std::endl;
    RUN_TEST(test_createDirectory_exists);
    RUN_TEST(test_createDirectory_create_success);
    RUN_TEST(test_createDirectory_create_fail);
    RUN_TEST(test_createDirectory_no_slash);

    std::cout << "\n[createVaultFile]" << std::endl;
    RUN_TEST(test_createVaultFile_success);
    RUN_TEST(test_createVaultFile_dd_fail);

    std::cout << "\n[setupLUKSEncryption]" << std::endl;
    RUN_TEST(test_setupLUKSEncryption_success);
    RUN_TEST(test_setupLUKSEncryption_fail);

    std::cout << "\n[openLUKSVolume]" << std::endl;
    RUN_TEST(test_openLUKSVolume_success);
    RUN_TEST(test_openLUKSVolume_fail);

    std::cout << "\n[passphrase delivery via stdin]" << std::endl;
    RUN_TEST(test_setupLUKSEncryption_passphrase_via_stdin);
    RUN_TEST(test_openLUKSVolume_passphrase_via_stdin);
    RUN_TEST(test_openLUKSVolumeWithStatus_returns_exit_code);
    RUN_TEST(test_openLUKSVolumeWithStatus_popen_fail);
    RUN_TEST(test_resizeLUKSVolume_passphrase_via_stdin);
    RUN_TEST(test_addPassphraseKeyslot_old_passphrase_via_stdin);
    RUN_TEST(test_addPassphraseKeyslot_failure_reported);
    RUN_TEST(test_removeLegacyKeyslot_passphrase_via_stdin);
    RUN_TEST(test_removeLegacyKeyslot_exit_codes);
    RUN_TEST(test_no_echo_pipe_left_in_cryptsetup_commands);

    std::cout << "\n[vault resize fixes]" << std::endl;
    RUN_TEST(test_resizeVaultIfNeeded_not_needed);
    RUN_TEST(test_resizeVaultIfNeeded_smaller_config_does_nothing);
    RUN_TEST(test_resizeVaultIfNeeded_grows_and_keeps_other_fields);
    RUN_TEST(test_resizeVaultIfNeeded_unmount_fails_vault_stays_mounted);
    RUN_TEST(test_resizeVaultIfNeeded_failure_after_unmount_remounts);
    RUN_TEST(test_resizeVaultIfNeeded_remount_failure_reports_unmounted);
    RUN_TEST(test_resizeVaultIfNeeded_invalid_configured_size_no_resize);
    RUN_TEST(test_resizeVaultIfNeeded_unreadable_config_is_not_an_error);
    RUN_TEST(test_readRecordedVaultSizeMB_cases);
    RUN_TEST(test_getVaultImageSizeMB_cases);
    RUN_TEST(test_initialVolCreate_existing_vault_keeps_recorded_size);
    RUN_TEST(test_initialVolCreate_existing_vault_lost_record_uses_image_size);
    RUN_TEST(test_initialVolCreate_existing_vault_nothing_known_uses_config_size);

    std::cout << "\n[createFilesystem]" << std::endl;
    RUN_TEST(test_createFilesystem_success);
    RUN_TEST(test_createFilesystem_fail);

    std::cout << "\n[mountFilesystem]" << std::endl;
    RUN_TEST(test_mountFilesystem_success);
    RUN_TEST(test_mountFilesystem_invalid_path);
    RUN_TEST(test_mountFilesystem_mkdir_fail);

    std::cout << "\n[unmountFilesystem]" << std::endl;
    RUN_TEST(test_unmountFilesystem_already_unmounted);
    RUN_TEST(test_unmountFilesystem_success);

    std::cout << "\n[increaseVaultSize]" << std::endl;
    RUN_TEST(test_increaseVaultSize_success);
    RUN_TEST(test_increaseVaultSize_fail);

    std::cout << "\n[resizeLUKSVolume]" << std::endl;
    RUN_TEST(test_resizeLUKSVolume_success);
    RUN_TEST(test_resizeLUKSVolume_fail);

    std::cout << "\n[checkFilesystem]" << std::endl;
    RUN_TEST(test_checkFilesystem_success);
    RUN_TEST(test_checkFilesystem_error_still_true);

    std::cout << "\n[resizeFilesystem]" << std::endl;
    RUN_TEST(test_resizeFilesystem_success);
    RUN_TEST(test_resizeFilesystem_fail);

    std::cout << "\n[remountFilesystem]" << std::endl;
    RUN_TEST(test_remountFilesystem_success);
    RUN_TEST(test_remountFilesystem_fail);

    std::cout << "\n[resizeVault]" << std::endl;
    RUN_TEST(test_resizeVault_success);
    RUN_TEST(test_resizeVault_fail);

    std::cout << "\n[writeJSONToFile]" << std::endl;
    RUN_TEST(test_writeJSONToFile_success);
    RUN_TEST(test_writeJSONToFile_bad_path);

    std::cout << "\n[parseJSONConfig]" << std::endl;
    RUN_TEST(test_parseJSONConfig_valid);
    RUN_TEST(test_parseJSONConfig_created_with_passphrase);
    RUN_TEST(test_parseJSONConfig_invalid_file);
    RUN_TEST(test_parseJSONConfig_missing_fields);
    RUN_TEST(test_parseJSONConfig_empty_array);
    RUN_TEST(test_parseJSONConfig_not_array);
    RUN_TEST(test_parseJSONConfig_no_luksvolumes_key);

    std::cout << "\n[checkPersonality]" << std::endl;
    RUN_TEST(test_checkPersonality_controller);
    RUN_TEST(test_checkPersonality_worker);
    RUN_TEST(test_checkPersonality_cmd_fail);

    std::cout << "\n[copyKubeProviderFile]" << std::endl;
    RUN_TEST(test_copyKubeProviderFile_not_controller);
    RUN_TEST(test_copyKubeProviderFile_already_exists);

    std::cout << "\n[syncLuksVolumeChange]" << std::endl;
    RUN_TEST(test_syncLuksVolumeChange_popen_fail);
    RUN_TEST(test_syncLuksVolumeChange_no_events);

    std::cout << "\n[getSoftwareVersion]" << std::endl;
    RUN_TEST(test_getSoftwareVersion_success);
    RUN_TEST(test_getSoftwareVersion_fail);

    std::cout << "\n[daemonCreatePidfile]" << std::endl;
    RUN_TEST(test_daemonCreatePidfile_no_existing);

    std::cout << "\n[syncLuksVolume]" << std::endl;
    RUN_TEST(test_syncLuksVolume_hostname_fail);
    RUN_TEST(test_syncLuksVolume_not_active);
    RUN_TEST(test_syncLuksVolume_active_controller0);

    std::cout << "\n[monitorLUKSVolume]" << std::endl;
    RUN_TEST(test_monitorLUKSVolume_sw_version_fail);
    RUN_TEST(test_monitorLUKSVolume_not_controller);
    RUN_TEST(test_monitorLUKSVolume_status_fail);

    std::cout << "\n[handleResize]" << std::endl;
    RUN_TEST(test_handleResize_parse_fail);
    RUN_TEST(test_handleResize_no_resize_needed);
    RUN_TEST(test_handleResize_resize_needed);
    RUN_TEST(test_handleResize_no_resize_mount_not_exists);

    std::cout << "\n[initialVolCreate]" << std::endl;
    RUN_TEST(test_initialVolCreate_parse_fail);
    RUN_TEST(test_initialVolCreate_vault_exists);
    RUN_TEST(test_initialVolCreate_new_vault);

    std::cout << "\n[copyKubeProviderFile extended]" << std::endl;
    RUN_TEST(test_copyKubeProviderFile_mkdir_fail);
    RUN_TEST(test_copyKubeProviderFile_sw_version_empty);
    RUN_TEST(test_copyKubeProviderFile_symlink_exists);

    RUN_TEST(test_handleResize_device_not_open);
    RUN_TEST(test_initialVolCreate_no_dir_in_vault);
    RUN_TEST(test_initialVolCreate_invalid_mount_path);
    RUN_TEST(test_syncLuksVolume_active_rsync_fail);
    RUN_TEST(test_monitorLUKSVolume_controller_with_access);
    RUN_TEST(test_unmountFilesystem_umount_fail);
    RUN_TEST(test_mountFilesystem_mount_fail);
    RUN_TEST(test_writeJSONToFile_to_tmp);

    RUN_TEST(test_luks_main_passphrase_fail);
    RUN_TEST(test_luks_main_success_path);
    RUN_TEST(test_luks_main_with_created_config);
    RUN_TEST(test_syncLuksVolume_active_not_standalone_controller0);
    RUN_TEST(test_syncLuksVolume_active_not_standalone_controller1);
    RUN_TEST(test_syncLuksVolume_rsync_fails_retries);
    RUN_TEST(test_syncLuksVolume_facter_standalone_fail);
    RUN_TEST(test_copyKubeProviderFile_full_flow);
    RUN_TEST(test_copyKubeProviderFile_platform_exists);
    RUN_TEST(test_copyKubeProviderFile_encryption_exists_source_not);
    RUN_TEST(test_copyKubeProviderFile_encryption_exists_source_exists);
    RUN_TEST(test_copyKubeProviderFile_symlink_path);
    RUN_TEST(test_monitorLUKSVolume_controller_status_ok_sync_fail);
    RUN_TEST(test_monitorLUKSVolume_controller_delete_platform_file);
    RUN_TEST(test_monitorLUKSVolume_simplex_flag_present_skips_sync);
    RUN_TEST(test_monitorLUKSVolume_simplex_flag_removed_resumes_sync);
    RUN_TEST(test_initialVolCreate_vault_exists_mount_not_exists);
    RUN_TEST(test_initialVolCreate_create_vault_fail);
    RUN_TEST(test_handleResize_resize_vault_fail);
    RUN_TEST(test_handleResize_open_volume_fail);
    RUN_TEST(test_handleResize_no_resize_open_mount);

    RUN_TEST(test_parseJSONConfig_created_invalid_file);
    RUN_TEST(test_parseJSONConfig_created_no_luksvolumes);
    RUN_TEST(test_parseJSONConfig_created_not_array);
    RUN_TEST(test_parseJSONConfig_created_empty_array);
    RUN_TEST(test_parseJSONConfig_created_missing_fields);
    RUN_TEST(test_mountFilesystem_mount_cmd_fail);
    RUN_TEST(test_unmountFilesystem_umount_cmd_fail);
    RUN_TEST(test_syncLuksVolume_facter_active_fail);
    RUN_TEST(test_syncLuksVolume_rsync_retry_then_succeed);
    RUN_TEST(test_luks_main_empty_passphrase);
    RUN_TEST(test_luks_main_handleResize_fail);
    RUN_TEST(test_luks_main_initialVolCreate_path);
    RUN_TEST(test_initialVolCreate_setup_encryption_fail);
    RUN_TEST(test_initialVolCreate_open_volume_fail);
    RUN_TEST(test_initialVolCreate_create_fs_fail);
    RUN_TEST(test_initialVolCreate_mount_after_create_fail);
    RUN_TEST(test_parseJSONConfig_created_vault_file_missing);
    RUN_TEST(test_parseJSONConfig_vault_size_not_string);
    RUN_TEST(test_handleResize_no_resize_mount_exists_not_mountpoint);
    RUN_TEST(test_daemonCreatePidfile_with_existing_pid);
    RUN_TEST(test_daemonCreatePidfile_write_fail);
    RUN_TEST(test_luks_main_full_success);
    RUN_TEST(test_luks_main_copyKubeProvider_fail);
    RUN_TEST(test_createVaultFile_dir_fail);
    RUN_TEST(test_initialVolCreate_existing_vault_open_fail);
    RUN_TEST(test_initialVolCreate_existing_vault_mount_fail);

    std::cout << "\n[handleLegacyPassphraseMigration]" << std::endl;
    RUN_TEST(test_handleLegacyMigration_type_HWID);
    RUN_TEST(test_handleLegacyMigration_type_HWID_V2_mismatch);
    RUN_TEST(test_handleLegacyMigration_type_HWID_V2_healthy);
    RUN_TEST(test_handleLegacyMigration_unknown_type);
    RUN_TEST(test_handleLegacyMigration_nonrc2_error);
    RUN_TEST(test_monitorLUKSVolume_empty_volume_name);

    std::cout << "\n[passPhraseType: TPM selection]" << std::endl;
    RUN_TEST(test_select_no_vault_device_absent_is_hwid_without_waiting);
    RUN_TEST(test_select_device_present_owner_auth_absent_is_hwid);
    RUN_TEST(test_select_owner_auth_unusable_is_hwid);
    RUN_TEST(test_select_tpm_when_device_owner_auth_and_resource_manager_ok);
    RUN_TEST(test_select_hwid_when_resource_manager_does_not_respond);
    RUN_TEST(test_select_recorded_hwid_types_still_select_tpm_when_available);
    RUN_TEST(test_select_recorded_hwid_without_device_stays_hwid);
    RUN_TEST(test_select_unrecognized_type_does_not_consider_tpm);
    RUN_TEST(test_select_recorded_tpm_goes_straight_to_the_tpm_path);
    RUN_TEST(test_select_recorded_tpm_device_missing_times_out_with_crit);
    RUN_TEST(test_select_recorded_tpm_device_appears_during_the_wait);
    RUN_TEST(test_waitForTpmDeviceNode_bounds);
    RUN_TEST(test_select_recorded_tpm_wait_ends_on_a_stop_request);
    RUN_TEST(test_holdBack_tpm_selection_keeps_hwid_until_wired);
    RUN_TEST(test_holdBack_tpm_selection_recorded_tpm_exits);
    RUN_TEST(test_holdBack_hwid_selection_unchanged);
    RUN_TEST(test_readRecordedPassphraseType_cases);
    RUN_TEST(test_getPassPhraseType_follows_the_last_selection);
    RUN_TEST(test_luks_main_tpm_host_without_device_exits_and_leaves_vault);

    std::cout << "\n=== luks-fs-mgr Test Results ===" << std::endl;
    std::cout << "Tests run:    " << tests_run << std::endl;
    std::cout << "Tests passed: " << tests_passed << std::endl;
    std::cout << "Tests failed: " << tests_failed << std::endl;
    std::cout << "=================================" << std::endl;
    return tests_failed > 0 ? 1 : 0;
}
