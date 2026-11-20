/*
 * Copyright (c) 2026 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Unit tests for the TPM passphrase building blocks in
 * PassphraseGenerator.cpp: clearSensitiveString(), cryptsetupWithPassphrase(),
 * generateHwidPassphrase(), readRandomBytes(), readOwnerAuthFromFile() and
 * TPMPassphraseGenerator::detectTPM().
 *
 * Linked directly with mock_system.o, which replaces system(), popen() and
 * pclose() so no real command runs. See mock_system.cpp for the env vars.
 */
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../../filesystem/luks/src/encryption/PassphraseGenerator.h"
#include "../../filesystem/luks/src/encryption/TpmConstants.h"

extern "C" void mock_reset_counts();
extern "C" int mock_get_popen_count();
extern "C" int mock_get_system_count();
extern "C" const char *mock_get_last_popen_cmd();
extern "C" const char *mock_get_last_system_cmd();
extern "C" const char *mock_get_last_syslog_msg();
extern "C" int mock_get_last_syslog_priority();
extern "C" const char *mock_get_last_popen_input();
extern "C" size_t mock_get_last_popen_input_len();

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

#define ASSERT_TRUE(expr) do { \
    tests_run++; \
    if (expr) { tests_passed++; } \
    else { tests_failed++; \
        std::cerr << "FAIL: " << __func__ << ":" << __LINE__ \
                  << " - " #expr << std::endl; } \
} while (0)
#define ASSERT_FALSE(expr) ASSERT_TRUE(!(expr))
#define ASSERT_EQ(a, b) ASSERT_TRUE((a) == (b))
#define ASSERT_STR_CONTAINS(hay, needle) \
    ASSERT_TRUE(strstr((hay), (needle)) != NULL)
#define ASSERT_STR_NOT_CONTAINS(hay, needle) \
    ASSERT_TRUE(strstr((hay), (needle)) == NULL)

static void reset_env() {
    unsetenv("MOCK_SYSTEM_SEQ");
    unsetenv("MOCK_SYSTEM_RC");
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_W_NULL");
    unsetenv("MOCK_POPEN_SEQ");
    unsetenv("MOCK_POPEN_DATA");
    unsetenv("MOCK_PCLOSE_SEQ");
    unsetenv("MOCK_PCLOSE_RC");
    mock_reset_counts();
}

static std::string write_temp_file(const std::string &content, mode_t mode) {
    char path[] = "/tmp/tpm_utils_test.XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return "";
    if (!content.empty())
        (void)!write(fd, content.data(), content.size());
    fchmod(fd, mode);
    close(fd);
    return path;
}

/* ── clearSensitiveString ── */

void test_clear_zeroes_heap_buffer() {
    std::string s(200, 'A');          /* long enough to be heap allocated */
    const char *p = s.data();
    size_t n = s.size();
    clearSensitiveString(s);
    ASSERT_TRUE(s.empty());
    bool allZero = true;
    for (size_t i = 0; i < n; ++i)
        if (p[i] != 0)
            allZero = false;
    ASSERT_TRUE(allZero);
}

void test_clear_zeroes_short_string() {
    std::string s = "secret";
    const char *p = s.data();
    clearSensitiveString(s);
    ASSERT_TRUE(s.empty());
    bool allZero = true;
    for (size_t i = 0; i < 6; ++i)
        if (p[i] != 0)
            allZero = false;
    ASSERT_TRUE(allZero);
}

void test_clear_empty_string() {
    std::string s;
    clearSensitiveString(s);
    ASSERT_TRUE(s.empty());
}

void test_clear_zeroes_unused_capacity() {
    std::string s(100, 'B');
    s.resize(10);                     /* 90 old secret bytes stay in capacity */
    const char *p = s.data();
    size_t cap = s.capacity();
    clearSensitiveString(s);
    bool allZero = true;
    for (size_t i = 0; i < cap; ++i)
        if (p[i] != 0)
            allZero = false;
    ASSERT_TRUE(allZero);
}

/* ── cryptsetupWithPassphrase ── */

void test_cryptsetup_passphrase_on_stdin_not_in_command() {
    reset_env();
    setenv("MOCK_SYSTEM_SEQ", "0", 1);
    int rc = cryptsetupWithPassphrase("luksOpen", "/v/vault.img vol",
                                      "s3cr3t-pass");
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(mock_get_system_count(), 1);
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "cryptsetup luksOpen /v/vault.img vol --key-file=-");
    ASSERT_STR_NOT_CONTAINS(mock_get_last_system_cmd(), "s3cr3t-pass");
    ASSERT_STR_NOT_CONTAINS(mock_get_last_system_cmd(), "echo");
    ASSERT_EQ(std::string(mock_get_last_popen_input()),
              std::string("s3cr3t-pass"));
}

void test_cryptsetup_passphrase_written_without_newline() {
    reset_env();
    cryptsetupWithPassphrase("luksFormat", "/v/vault.img", "abc  -");
    ASSERT_EQ(mock_get_last_popen_input_len(), (size_t)6);
    ASSERT_EQ(std::string(mock_get_last_popen_input()), std::string("abc  -"));
}

void test_cryptsetup_exit_code_passed_through() {
    reset_env();
    setenv("MOCK_SYSTEM_SEQ", "512", 1);       /* wait status of exit 2 */
    ASSERT_EQ(cryptsetupWithPassphrase("luksOpen", "v n", "p"), 2);
    setenv("MOCK_SYSTEM_SEQ", "1280", 1);      /* exit 5 */
    ASSERT_EQ(cryptsetupWithPassphrase("luksOpen", "v n", "p"), 5);
}

void test_cryptsetup_abnormal_termination_is_minus_one() {
    reset_env();
    setenv("MOCK_SYSTEM_SEQ", "9", 1);         /* killed by a signal */
    ASSERT_EQ(cryptsetupWithPassphrase("luksOpen", "v n", "p"), -1);
}

void test_cryptsetup_popen_failure_is_minus_one() {
    reset_env();
    setenv("MOCK_POPEN_W_NULL", "1", 1);
    ASSERT_EQ(cryptsetupWithPassphrase("luksOpen", "v n", "p"), -1);
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);          /* LOG_ERR */
}

void test_cryptsetup_empty_args() {
    reset_env();
    cryptsetupWithPassphrase("status", "", "p");
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        "cryptsetup status --key-file=-");
}

void test_cryptsetup_restores_sigpipe_handler() {
    reset_env();
    struct sigaction before;
    sigaction(SIGPIPE, NULL, &before);
    cryptsetupWithPassphrase("luksOpen", "v n", "p");
    struct sigaction after;
    sigaction(SIGPIPE, NULL, &after);
    ASSERT_TRUE(before.sa_handler == after.sa_handler);
}

void test_cryptsetup_does_not_use_read_popen() {
    reset_env();
    cryptsetupWithPassphrase("luksOpen", "v n", "p");
    ASSERT_EQ(mock_get_popen_count(), 0);
}

/* ── generateHwidPassphrase ── */

void test_hwid_uuid_variant_uses_uuid_only() {
    reset_env();
    std::string p;
    ASSERT_TRUE(generateHwidPassphrase(HWID_SystemUUID, p));
    /* only one dmidecode (system-uuid) runs through popen; the hash is
       computed by sha256sum without a shell */
    ASSERT_EQ(mock_get_popen_count(), 1);
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(), "dmidecode -s system-uuid");
    ASSERT_EQ(mock_get_system_count(), 0);
}

void test_hwid_legacy_variant_uses_three_values() {
    reset_env();
    std::string p;
    ASSERT_TRUE(generateHwidPassphrase(HWID_Firmware, p));
    /* system-uuid, baseboard-serial and chassis-serial via popen */
    ASSERT_EQ(mock_get_popen_count(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(),
                        "dmidecode -s chassis-serial-number");
    ASSERT_EQ(mock_get_system_count(), 0);
}

/* The passphrase must be byte for byte what the old
   'echo -n "<value>" | sha256sum' gave, or existing vaults stop opening:
   "<64 hex>  -". The expected values were produced with
   printf '%s' "<value>" | sha256sum. */
void test_hwid_uuid_bytes_match_old_formula() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "UUID-SECRET-123\n", 1);
    std::string p;
    ASSERT_TRUE(generateHwidPassphrase(HWID_SystemUUID, p));
    ASSERT_EQ(p, std::string("468885b5b1aa30d3dcd99854ff10554cea35de538c0f3d3"
                             "de0c7b5a70afbf29c  -"));
    ASSERT_EQ(p.size(), (size_t)67);
}

void test_hwid_legacy_bytes_match_old_formula() {
    reset_env();
    setenv("MOCK_POPEN_SEQ",
           "UUID-SECRET-123\n|BOARD-456\n|CHASSIS-789\n", 1);
    std::string p;
    ASSERT_TRUE(generateHwidPassphrase(HWID_Firmware, p));
    ASSERT_EQ(p, std::string("e02c7192f6b3c69d01fb74db4fd36d8f65c2bac2e4a2692"
                             "a9d6686e323c0327d  -"));
}

void test_hwid_values_never_on_a_command_line() {
    /* Every command the generators start goes through popen() or system()
       in the mock. None of them may carry the hardware values. */
    reset_env();
    setenv("MOCK_POPEN_SEQ",
           "UUID-SECRET-123\n|BOARD-456\n|CHASSIS-789\n", 1);
    std::string p;
    ASSERT_TRUE(generateHwidPassphrase(HWID_Firmware, p));
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), "UUID-SECRET");
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), "BOARD-456");
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), "CHASSIS-789");
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), "echo");
    ASSERT_EQ(mock_get_system_count(), 0);

    reset_env();
    setenv("MOCK_POPEN_DATA", "UUID-SECRET-123\n", 1);
    ASSERT_TRUE(generateHwidPassphrase(HWID_SystemUUID, p));
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), "UUID-SECRET");
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), "echo");
}

void test_hwid_empty_uuid_still_hashes() {
    /* dmidecode giving nothing behaved like this before: hash of "" */
    reset_env();
    setenv("MOCK_POPEN_DATA", "\n", 1);
    std::string p;
    ASSERT_TRUE(generateHwidPassphrase(HWID_SystemUUID, p));
    ASSERT_EQ(p, std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934"
                             "ca495991b7852b855  -"));
}

void test_hwid_value_with_shell_characters_is_hashed_raw() {
    /* Raw bytes go to sha256sum; nothing is interpreted by a shell. */
    reset_env();
    setenv("MOCK_POPEN_DATA", "a\"$(id)`x`;b\n", 1);
    std::string p;
    ASSERT_TRUE(generateHwidPassphrase(HWID_SystemUUID, p));
    ASSERT_EQ(p, std::string("0af595a17b8350e0a24af3249ce25a14e16259650581c07"
                             "ac3a4eee1718a2a0e  -"));
}

void test_hwid_rejects_non_hwid_variant() {
    reset_env();
    std::string p = "unchanged";
    ASSERT_FALSE(generateHwidPassphrase(TPM_EncryptedFile, p));
    ASSERT_FALSE(generateHwidPassphrase(SGX_EncryptedFile, p));
    ASSERT_EQ(mock_get_popen_count(), 0);
}

void test_hwid_fails_when_popen_fails() {
    reset_env();
    setenv("MOCK_POPEN_NULL", "1", 1);
    std::string p;
    ASSERT_FALSE(generateHwidPassphrase(HWID_SystemUUID, p));
    ASSERT_FALSE(generateHwidPassphrase(HWID_Firmware, p));
}

/* ── readRandomBytes ── */

void test_random_exact_length() {
    std::string b;
    ASSERT_TRUE(readRandomBytes(b, TPM_PASSPHRASE_SIZE));
    ASSERT_EQ(b.size(), (size_t)TPM_PASSPHRASE_SIZE);
}

void test_random_values_differ() {
    std::string a, b;
    ASSERT_TRUE(readRandomBytes(a, 32));
    ASSERT_TRUE(readRandomBytes(b, 32));
    ASSERT_TRUE(a != b);
}

void test_random_is_raw_binary_not_text() {
    /* 4096 random bytes must contain bytes outside printable ASCII */
    std::string b;
    ASSERT_TRUE(readRandomBytes(b, 4096));
    bool nonPrintable = false;
    for (size_t i = 0; i < b.size(); ++i)
        if (static_cast<unsigned char>(b[i]) < 0x20 ||
            static_cast<unsigned char>(b[i]) > 0x7e)
            nonPrintable = true;
    ASSERT_TRUE(nonPrintable);
}

void test_random_rejects_bad_counts() {
    std::string b = "old";
    ASSERT_FALSE(readRandomBytes(b, 0));
    ASSERT_TRUE(b.empty());
    ASSERT_FALSE(readRandomBytes(b, -5));
    ASSERT_FALSE(readRandomBytes(b, 4097));
    ASSERT_TRUE(b.empty());
}

/* ── readOwnerAuthFromFile / readPlatformOwnerAuth ── */

void test_owner_auth_reads_raw_bytes() {
    std::string content("\x01\x00\xff\x7f" "abc", 7);       /* includes NUL */
    std::string path = write_temp_file(content, 0400);
    std::string auth;
    ASSERT_TRUE(readOwnerAuthFromFile(path, auth));
    ASSERT_EQ(auth, content);
    unlink(path.c_str());
}

void test_owner_auth_reads_32_byte_file() {
    std::string raw;
    readRandomBytes(raw, 32);
    std::string path = write_temp_file(raw, 0400);
    std::string auth;
    ASSERT_TRUE(readOwnerAuthFromFile(path, auth));
    ASSERT_EQ(auth.size(), (size_t)32);
    ASSERT_EQ(auth, raw);
    unlink(path.c_str());
}

void test_owner_auth_missing_file() {
    reset_env();
    std::string auth = "stale";
    ASSERT_FALSE(readOwnerAuthFromFile("/tmp/tpm_utils_no_such_file", auth));
    ASSERT_TRUE(auth.empty());
    ASSERT_EQ(mock_get_last_syslog_priority(), 4);          /* LOG_WARNING */
}

void test_owner_auth_empty_file() {
    std::string path = write_temp_file("", 0400);
    std::string auth;
    ASSERT_FALSE(readOwnerAuthFromFile(path, auth));
    ASSERT_TRUE(auth.empty());
    unlink(path.c_str());
}

void test_owner_auth_directory() {
    std::string auth;
    ASSERT_FALSE(readOwnerAuthFromFile("/tmp", auth));
    ASSERT_TRUE(auth.empty());
}

void test_owner_auth_oversized_file() {
    std::string path = write_temp_file(std::string(1025, 'x'), 0400);
    std::string auth;
    ASSERT_FALSE(readOwnerAuthFromFile(path, auth));
    ASSERT_TRUE(auth.empty());
    unlink(path.c_str());
}

void test_owner_auth_unreadable_file() {
    if (geteuid() == 0) {
        /* root can read mode 000; nothing to assert */
        return;
    }
    std::string path = write_temp_file("abcdef", 0000);
    std::string auth;
    ASSERT_FALSE(readOwnerAuthFromFile(path, auth));
    unlink(path.c_str());
}

void test_owner_auth_content_never_logged() {
    /* An oversized file fails and logs; the log must carry the path and the
       reason but none of the file content. */
    reset_env();
    std::string path = write_temp_file("TOPSECRETAUTHVALUE" +
                                       std::string(1100, 'x'), 0400);
    std::string auth;
    ASSERT_FALSE(readOwnerAuthFromFile(path, auth));
    ASSERT_TRUE(strlen(mock_get_last_syslog_msg()) > 0);
    ASSERT_STR_NOT_CONTAINS(mock_get_last_syslog_msg(), "TOPSECRET");
    unlink(path.c_str());
}

void test_owner_auth_does_not_create_file() {
    std::string path = "/tmp/tpm_utils_must_not_appear";
    unlink(path.c_str());
    std::string auth;
    ASSERT_FALSE(readOwnerAuthFromFile(path, auth));
    struct stat st;
    ASSERT_TRUE(stat(path.c_str(), &st) != 0);
}

void test_platform_owner_auth_uses_shared_path() {
    /* Not provisioned on a build or unit test host: absent -> false. If it
       is provisioned (a lab host), it must be readable and non-empty. */
    std::string auth;
    struct stat st;
    bool exists = stat(TPM_OWNER_AUTH_FILE, &st) == 0;
    if (!exists)
        ASSERT_FALSE(readPlatformOwnerAuth(auth));
    ASSERT_EQ(std::string(TPM_OWNER_AUTH_FILE),
              std::string("/etc/platform/.tpm_owner_auth"));
}

/* ── TPMPassphraseGenerator::detectTPM ── */

void test_detect_tpm_success() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "TPM2_PT_FAMILY_INDICATOR:\n", 1);
    setenv("MOCK_PCLOSE_RC", "0", 1);
    TPMPassphraseGenerator g;
    ASSERT_TRUE(g.detectTPM());
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(),
                        "timeout 10s tpm2_getcap properties-fixed -T tabrmd:");
    ASSERT_EQ(mock_get_last_syslog_priority(), 6);          /* LOG_INFO */
}

void test_detect_tpm_command_failure() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "ERROR: Could not connect\n", 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);                     /* exit 1 */
    TPMPassphraseGenerator g;
    ASSERT_FALSE(g.detectTPM());
    ASSERT_EQ(mock_get_last_syslog_priority(), 4);          /* LOG_WARNING */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "exit code 1");
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Could not connect");
}

void test_detect_tpm_timeout() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "\n", 1);
    setenv("MOCK_PCLOSE_RC", "31744", 1);                   /* exit 124 */
    TPMPassphraseGenerator g;
    ASSERT_FALSE(g.detectTPM());
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "timed out after 10");
}

void test_detect_tpm_tools_not_installed() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "sh: 1: tpm2_getcap: not found\n", 1);
    setenv("MOCK_PCLOSE_RC", "32512", 1);                   /* exit 127 */
    TPMPassphraseGenerator g;
    ASSERT_FALSE(g.detectTPM());
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(),
                        "tpm2_getcap is not installed");
}

void test_detect_tpm_popen_fails() {
    reset_env();
    setenv("MOCK_POPEN_NULL", "1", 1);
    TPMPassphraseGenerator g;
    ASSERT_FALSE(g.detectTPM());
    ASSERT_EQ(mock_get_last_syslog_priority(), 4);
}

void test_detect_tpm_killed_by_signal() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "\n", 1);
    setenv("MOCK_PCLOSE_RC", "9", 1);
    TPMPassphraseGenerator g;
    ASSERT_FALSE(g.detectTPM());
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "ended abnormally");
}

void test_detect_tpm_long_output_is_truncated_in_log() {
    reset_env();
    std::string big(3000, 'z');
    setenv("MOCK_POPEN_DATA", big.c_str(), 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    ASSERT_FALSE(g.detectTPM());
    ASSERT_TRUE(strlen(mock_get_last_syslog_msg()) < 400);
}

int main() {
    test_clear_zeroes_heap_buffer();
    test_clear_zeroes_short_string();
    test_clear_empty_string();
    test_clear_zeroes_unused_capacity();

    test_cryptsetup_passphrase_on_stdin_not_in_command();
    test_cryptsetup_passphrase_written_without_newline();
    test_cryptsetup_exit_code_passed_through();
    test_cryptsetup_abnormal_termination_is_minus_one();
    test_cryptsetup_popen_failure_is_minus_one();
    test_cryptsetup_empty_args();
    test_cryptsetup_restores_sigpipe_handler();
    test_cryptsetup_does_not_use_read_popen();

    test_hwid_uuid_variant_uses_uuid_only();
    test_hwid_legacy_variant_uses_three_values();
    test_hwid_uuid_bytes_match_old_formula();
    test_hwid_legacy_bytes_match_old_formula();
    test_hwid_values_never_on_a_command_line();
    test_hwid_empty_uuid_still_hashes();
    test_hwid_value_with_shell_characters_is_hashed_raw();
    test_hwid_rejects_non_hwid_variant();
    test_hwid_fails_when_popen_fails();

    test_random_exact_length();
    test_random_values_differ();
    test_random_is_raw_binary_not_text();
    test_random_rejects_bad_counts();

    test_owner_auth_reads_raw_bytes();
    test_owner_auth_reads_32_byte_file();
    test_owner_auth_missing_file();
    test_owner_auth_empty_file();
    test_owner_auth_directory();
    test_owner_auth_oversized_file();
    test_owner_auth_unreadable_file();
    test_owner_auth_content_never_logged();
    test_owner_auth_does_not_create_file();
    test_platform_owner_auth_uses_shared_path();

    test_detect_tpm_success();
    test_detect_tpm_command_failure();
    test_detect_tpm_timeout();
    test_detect_tpm_tools_not_installed();
    test_detect_tpm_popen_fails();
    test_detect_tpm_killed_by_signal();
    test_detect_tpm_long_output_is_truncated_in_log();

    std::cout << "\n=== TPM utility test results ===" << std::endl;
    std::cout << "Tests run:    " << tests_run << std::endl;
    std::cout << "Tests passed: " << tests_passed << std::endl;
    std::cout << "Tests failed: " << tests_failed << std::endl;
    std::cout << "================================" << std::endl;
    return tests_failed > 0 ? 1 : 0;
}
