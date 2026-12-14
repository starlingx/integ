/*
 * Copyright (c) 2026 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Unit tests for the TPM passphrase building blocks in
 * PassphraseGenerator.cpp: clearSensitiveString(), cryptsetupWithPassphrase(),
 * generateHwidPassphrase(), readRandomBytes(), readOwnerAuthFromFile(),
 * TPMPassphraseGenerator::detectTPM(), the TPM NV index operations and the
 * sealing (sealNewPassphrase) and unsealing (unsealPassphrase) flows.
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
extern "C" int mock_get_sleep_count();
extern "C" unsigned int mock_get_sleep_total();
extern "C" int mock_get_syslog_count_at(int priority);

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
    unsetenv("MOCK_POPEN_STDERR_SEQ");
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
    /* The platform format: 16 random bytes written as 32 hex
       characters, no trailing newline. Read back unchanged. */
    std::string raw;
    readRandomBytes(raw, 16);
    static const char hex[] = "0123456789abcdef";
    std::string content;
    for (size_t i = 0; i < raw.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        content += hex[c >> 4];
        content += hex[c & 0x0f];
    }
    ASSERT_EQ(content.size(), (size_t)32);
    std::string path = write_temp_file(content, 0400);
    std::string auth;
    ASSERT_TRUE(readOwnerAuthFromFile(path, auth));
    ASSERT_EQ(auth.size(), (size_t)32);
    ASSERT_EQ(auth, content);
    unlink(path.c_str());
}

void test_owner_auth_trailing_newline_not_stripped() {
    /* The reader returns the file as is; it does not strip a newline. */
    std::string content = "0123456789abcdef0123456789abcdef\n";
    std::string path = write_temp_file(content, 0400);
    std::string auth;
    ASSERT_TRUE(readOwnerAuthFromFile(path, auth));
    ASSERT_EQ(auth, content);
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

/* ── TPM NV index operations ── */

class TPMPassphraseGeneratorTestAccess {
 public:
    static bool define(TPMPassphraseGenerator &g) { return g.defineNVIndex(); }
    static bool write(TPMPassphraseGenerator &g, const std::string &d) {
        return g.writeNVIndex(d);
    }
    static bool read(TPMPassphraseGenerator &g, std::string &d) {
        return g.readNVIndex(d);
    }
    static bool run(TPMPassphraseGenerator &g, const std::string &cmd,
                    std::string &out, int t) {
        return g.runTpmCmd(cmd, out, t);
    }
    static const std::string &lastError(TPMPassphraseGenerator &g) {
        return g.lastTpmError_;
    }
    static void setAuthFile(TPMPassphraseGenerator &g, const std::string &p) {
        g.ownerAuthFile_ = p;
    }
};
typedef TPMPassphraseGeneratorTestAccess NV;

static const char *NV_PUBLIC_OURS =
    "0x1800001:\n"
    "  name: 000b0123456789abcdef0123456789abcdef0123456789abcdef0123456789ab\n"
    "  hash algorithm:\n"
    "    friendly: sha256\n"
    "    value: 0xB\n"
    "  attributes:\n"
    "    friendly: ownerwrite|ownerread\n"
    "    value: 0x20002\n"
    "  size: 32\n";

static std::string nv_public(const char *attrValue, const char *size) {
    return std::string("0x1800001:\n  name: 000b00\n  hash algorithm:\n"
                       "    friendly: sha256\n    value: 0xB\n"
                       "  attributes:\n    friendly: x\n    value: ") +
           attrValue + "\n  size: " + size + "\n";
}

static const char *ERR_BAD_AUTH =
    "ERROR: Esys_NV_Read(0x9A2) - tpm:session(1):authorization failure "
    "without DA implications\nERROR: Unable to run tpm2_nvread\n";

void test_run_tpm_cmd_adds_timeout_and_stderr() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "out\n", 1);
    setenv("MOCK_PCLOSE_RC", "0", 1);
    TPMPassphraseGenerator g;
    std::string out;
    ASSERT_TRUE(NV::run(g, "tpm2_x a b", out, 7));
    ASSERT_EQ(std::string(mock_get_last_popen_cmd()),
              std::string("timeout 7s tpm2_x a b 2>&1"));
    ASSERT_EQ(out, std::string("out\n"));
    ASSERT_TRUE(NV::lastError(g).empty());
}

void test_run_tpm_cmd_failure_clears_output() {
    reset_env();
    setenv("MOCK_POPEN_DATA", ERR_BAD_AUTH, 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    std::string out = "stale";
    ASSERT_FALSE(NV::run(g, "tpm2_nvread 0x01800001", out, 5));
    ASSERT_TRUE(out.empty());
    ASSERT_STR_CONTAINS(NV::lastError(g).c_str(), "tpm2_nvread exit code 1");
    ASSERT_STR_CONTAINS(NV::lastError(g).c_str(), "Esys_NV_Read(0x9A2)");
    /* only the first ERROR line is kept */
    ASSERT_STR_NOT_CONTAINS(NV::lastError(g).c_str(), "Unable to run");
}

void test_run_tpm_cmd_prefers_tool_error_line() {
    /* real tpm2-tools 5.x output for a wrong owner auth (XR11, Nuvoton) */
    reset_env();
    setenv("MOCK_POPEN_DATA",
           "WARNING:esys:src/tss2-esys/api/Esys_NV_Read.c:311:"
           "Esys_NV_Read_Finish() Received TPM Error\n"
           "ERROR:esys:src/tss2-esys/api/Esys_NV_Read.c:114:Esys_NV_Read() "
           "Esys Finish ErrorCode (0x000009a2)\n"
           "ERROR: Esys_NV_Read(0x9A2) - tpm:session(1):authorization "
           "failure without DA implications\n"
           "ERROR: Unable to run tpm2_nvread\n", 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    std::string out;
    ASSERT_FALSE(NV::run(g, "tpm2_nvread x", out, 5));
    ASSERT_STR_CONTAINS(NV::lastError(g).c_str(),
                        ": ERROR: Esys_NV_Read(0x9A2) - tpm:session(1)");
    ASSERT_STR_NOT_CONTAINS(NV::lastError(g).c_str(), "esys:src");
}

void test_run_tpm_cmd_timeout_and_missing_tool() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "\n", 1);
    setenv("MOCK_PCLOSE_SEQ", "31744,32512", 1);     /* exit 124, 127 */
    TPMPassphraseGenerator g;
    std::string out;
    ASSERT_FALSE(NV::run(g, "tpm2_nvread x", out, 5));
    ASSERT_STR_CONTAINS(NV::lastError(g).c_str(), "timed out after 5 seconds");
    ASSERT_FALSE(NV::run(g, "tpm2_nvread x", out, 5));
    ASSERT_STR_CONTAINS(NV::lastError(g).c_str(), "tpm2_nvread is not installed");
}

void test_run_tpm_cmd_popen_fails_and_signal() {
    reset_env();
    setenv("MOCK_POPEN_NULL", "1", 1);
    TPMPassphraseGenerator g;
    std::string out;
    ASSERT_FALSE(NV::run(g, "tpm2_nvread x", out, 5));
    ASSERT_STR_CONTAINS(NV::lastError(g).c_str(), "could not run tpm2_nvread");
    reset_env();
    setenv("MOCK_POPEN_DATA", "\n", 1);
    setenv("MOCK_PCLOSE_RC", "9", 1);
    ASSERT_FALSE(NV::run(g, "tpm2_nvread x", out, 5));
    ASSERT_STR_CONTAINS(NV::lastError(g).c_str(), "ended abnormally");
}

void test_run_tpm_cmd_error_line_sanitized_and_truncated() {
    reset_env();
    std::string data = "ERROR: \x01\x7f" + std::string(400, 'q') + "\n";
    setenv("MOCK_POPEN_DATA", data.c_str(), 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    std::string out;
    ASSERT_FALSE(NV::run(g, "tpm2_nvread x", out, 5));
    const std::string &e = NV::lastError(g);
    ASSERT_STR_CONTAINS(e.c_str(), "ERROR: ??");
    ASSERT_TRUE(e.size() < 220);
    bool printable = true;
    for (size_t i = 0; i < e.size(); ++i)
        if (static_cast<unsigned char>(e[i]) < 0x20 ||
            static_cast<unsigned char>(e[i]) > 0x7e)
            printable = false;
    ASSERT_TRUE(printable);
}

/* What tpm2_nvreadpublic prints on XR11 when the index is not defined:
 * TSS library lines first, then the tool's own line. */
static const char *ERR_NV_UNDEFINED =
    "WARNING:esys:src/tss2-esys/api/Esys_TR_FromTPMPublic.c:323:"
    "Esys_TR_FromTPMPublic_Finish() Error = 0x18b\n"
    "ERROR:esys:src/tss2-esys/api/Esys_TR_FromTPMPublic.c:177:"
    "Esys_TR_FromTPMPublic() Error = 0x18b\n"
    "ERROR: Esys_TR_FromTPMPublic(0x18B) - tpm:handle(1):the handle is not "
    "correct for the use\n"
    "ERROR: Unable to run tpm2_nvreadpublic\n";

static NvIndexState check_nv(const char *data, const char *rc) {
    reset_env();
    setenv("MOCK_POPEN_DATA", data, 1);
    setenv("MOCK_PCLOSE_RC", rc, 1);
    TPMPassphraseGenerator g;
    return g.checkNVIndex();
}

void test_nv_check_ours() {
    ASSERT_TRUE(check_nv(NV_PUBLIC_OURS, "0") == NvIndexState::Ours);
    ASSERT_EQ(std::string(mock_get_last_popen_cmd()),
              std::string("timeout 5s tpm2_nvreadpublic 0x01800001 "
                          "-T tabrmd: 2>&1"));
    /* the public area needs no owner auth */
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), "-P");
}

void test_nv_check_ours_ignores_written_bit() {
    std::string pub = nv_public("0x20020002", "32");
    ASSERT_TRUE(check_nv(pub.c_str(), "0") == NvIndexState::Ours);
}

void test_nv_check_absent_only_on_0x18B() {
    ASSERT_TRUE(check_nv(ERR_NV_UNDEFINED, "256") == NvIndexState::Absent);
    ASSERT_EQ(mock_get_last_syslog_priority(), 6);            /* LOG_INFO */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "is not defined");
    /* older tpm2-tools name the NV command itself */
    ASSERT_TRUE(check_nv("ERROR: Esys_NV_ReadPublic(0x18B) - tpm:handle(1):"
                         "the handle is not correct for the use\n", "256") ==
                NvIndexState::Absent);
}

void test_nv_check_unknown_when_tpm_not_asked() {
    /* timeout, tool missing, killed: the TPM never answered */
    const char *rcs[] = { "31744", "32512", "9" };    /* 124, 127, signal */
    for (size_t i = 0; i < sizeof(rcs) / sizeof(rcs[0]); ++i) {
        /* even if the output happens to hold the 0x18B line */
        ASSERT_TRUE(check_nv(ERR_NV_UNDEFINED, rcs[i]) ==
                    NvIndexState::Unknown);
        ASSERT_EQ(mock_get_last_syslog_priority(), 4);     /* LOG_WARNING */
        ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Could not read");
    }
    ASSERT_TRUE(check_nv("\n", "31744") == NvIndexState::Unknown);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "timed out after 5");

    reset_env();
    setenv("MOCK_POPEN_NULL", "1", 1);
    TPMPassphraseGenerator g;
    ASSERT_TRUE(g.checkNVIndex() == NvIndexState::Unknown);
}

void test_nv_check_unknown_when_resource_manager_down() {
    /* tpm2-abrmd not running: the TCTI fails before any TPM command */
    ASSERT_TRUE(check_nv(
        "ERROR:tcti:src/tss2-tcti/tcti-tabrmd.c:... Failed to connect to "
        "tabrmd\nERROR: Could not load tcti, got: \"tabrmd:\"\n", "256") ==
        NvIndexState::Unknown);
    ASSERT_EQ(mock_get_last_syslog_priority(), 4);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Failed to connect");
}

void test_nv_check_unknown_on_other_response_codes() {
    const char *errs[] = {
        "ERROR: Esys_TR_FromTPMPublic(0x98E) - tpm:session(1):x\n",
        "ERROR: Esys_TR_FromTPMPublic(0x28B) - tpm:handle(2):x\n",
        "ERROR: Esys_TR_FromTPMPublic(0x18B0) - x\n",
        "ERROR: Esys_TR_FromTPMPublic(0x18Bz) - x\n",
        "ERROR: Esys_TR_FromTPMPublic(18B) - x\n",
        "ERROR: Esys_TR_FromTPMPublic(0x) - x\n",
        "ERROR: Esys_TR_FromTPMPublic - x\n(0x18B)\n",
        "ERROR:esys:x Error = 0x18b\n",
        "nothing useful\n",
    };
    for (size_t i = 0; i < sizeof(errs) / sizeof(errs[0]); ++i) {
        ASSERT_TRUE(check_nv(errs[i], "256") == NvIndexState::Unknown);
        ASSERT_EQ(mock_get_last_syslog_priority(), 4);
    }
}

void test_nv_check_response_code_not_kept_between_calls() {
    reset_env();
    setenv("MOCK_POPEN_DATA", ERR_NV_UNDEFINED, 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    ASSERT_TRUE(g.checkNVIndex() == NvIndexState::Absent);
    setenv("MOCK_POPEN_DATA", "\n", 1);
    setenv("MOCK_PCLOSE_RC", "31744", 1);
    ASSERT_TRUE(g.checkNVIndex() == NvIndexState::Unknown);
    setenv("MOCK_PCLOSE_RC", "0", 1);
    setenv("MOCK_POPEN_DATA", NV_PUBLIC_OURS, 1);
    ASSERT_TRUE(g.checkNVIndex() == NvIndexState::Ours);
}

void test_nv_check_foreign_wrong_size() {
    std::string pub = nv_public("0x20002", "64");
    ASSERT_TRUE(check_nv(pub.c_str(), "0") == NvIndexState::Foreign);
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);            /* LOG_ERR */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "size 64");
}

void test_nv_check_foreign_wrong_attributes() {
    const char *others[] = {
        "0x40004",       /* authwrite|authread */
        "0x20000",       /* ownerread only */
        "0x2",           /* ownerwrite only */
        "0x20402",       /* ownerread|ownerwrite|policy_delete */
        "0x2020002",     /* ownerread|ownerwrite|no_da */
        "0x20012",       /* counter index type */
        "0x30020002",    /* written|readlocked */
    };
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); ++i) {
        std::string pub = nv_public(others[i], "32");
        ASSERT_TRUE(check_nv(pub.c_str(), "0") == NvIndexState::Foreign);
        ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "in use by something");
    }
}

void test_nv_check_unparseable_is_unknown() {
    const char *bad[] = {
        "0x1800001:\n  size: 32\n",                       /* no attributes */
        "0x1800001:\n  attributes:\n    value: 0x20002\n", /* no size */
        "garbage\n",
        "0x1800001:\n  attributes:\n    value: zz\n  size: 32\n",
        /* "value:" under "hash algorithm" is not the attributes */
        "0x1800001:\n  hash algorithm:\n    friendly: sha256\n"
        "    value: 0x20002\n  size: 32\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        ASSERT_TRUE(check_nv(bad[i], "0") == NvIndexState::Unknown);
        ASSERT_EQ(mock_get_last_syslog_priority(), 3);
        ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(),
                            "could not be read");
    }
}

void test_nv_define_command() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "nv-index: 0x1800001\n", 1);
    setenv("MOCK_PCLOSE_RC", "0", 1);
    TPMPassphraseGenerator g;
    ASSERT_TRUE(NV::define(g));
    ASSERT_EQ(std::string(mock_get_last_popen_cmd()),
              std::string("timeout 5s tpm2_nvdefine 0x01800001 -C o "
                          "-P file:/etc/platform/.tpm_owner_auth -s 32 "
                          "-a \"ownerread|ownerwrite\" -T tabrmd: 2>&1"));
    ASSERT_EQ(mock_get_last_syslog_priority(), 6);
}

void test_nv_define_failure_logs_code() {
    reset_env();
    setenv("MOCK_POPEN_DATA",
           "ERROR: Esys_NV_DefineSpace(0x14C) - tpm:error(2.0): NV Index "
           "or persistent object already defined\n", 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    ASSERT_FALSE(NV::define(g));
    ASSERT_EQ(mock_get_last_syslog_priority(), 4);            /* LOG_WARNING */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "0x14C");
}

void test_nv_write_data_on_stdin() {
    reset_env();
    setenv("MOCK_SYSTEM_RC", "0", 1);
    TPMPassphraseGenerator g;
    std::string data(32, 'S');
    ASSERT_TRUE(NV::write(g, data));
    ASSERT_EQ(mock_get_system_count(), 1);
    ASSERT_EQ(std::string(mock_get_last_system_cmd()),
              std::string("timeout 5s tpm2_nvwrite 0x01800001 -C o "
                          "-P file:/etc/platform/.tpm_owner_auth -i - "
                          "-T tabrmd: >/dev/null 2>&1"));
    ASSERT_EQ(mock_get_last_popen_input_len(), (size_t)32);
    ASSERT_EQ(std::string(mock_get_last_popen_input()), data);
    ASSERT_STR_NOT_CONTAINS(mock_get_last_system_cmd(), "SSSS");
    ASSERT_EQ(mock_get_popen_count(), 0);          /* no read-mode popen */
}

void test_nv_write_refuses_wrong_size() {
    TPMPassphraseGenerator g;
    const size_t sizes[] = {0, 31, 33, 64};
    for (size_t i = 0; i < 4; ++i) {
        reset_env();
        ASSERT_FALSE(NV::write(g, std::string(sizes[i], 'S')));
        ASSERT_EQ(mock_get_system_count(), 0);
        ASSERT_EQ(mock_get_last_syslog_priority(), 3);
    }
}

void test_nv_write_failure_and_timeout() {
    reset_env();
    setenv("MOCK_SYSTEM_SEQ", "256,31744", 1);
    TPMPassphraseGenerator g;
    std::string data(32, 'S');
    ASSERT_FALSE(NV::write(g, data));
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "tpm2_nvwrite exit code 1");
    ASSERT_FALSE(NV::write(g, data));
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "timed out after 5");
    ASSERT_STR_NOT_CONTAINS(mock_get_last_syslog_msg(), "SSSS");
}

void test_nv_write_popen_fails() {
    reset_env();
    setenv("MOCK_POPEN_W_NULL", "1", 1);
    TPMPassphraseGenerator g;
    ASSERT_FALSE(NV::write(g, std::string(32, 'S')));
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "could not run tpm2_nvwrite");
}

void test_nv_write_restores_sigpipe_handler() {
    reset_env();
    struct sigaction before;
    sigaction(SIGPIPE, NULL, &before);
    TPMPassphraseGenerator g;
    NV::write(g, std::string(32, 'S'));
    struct sigaction after;
    sigaction(SIGPIPE, NULL, &after);
    ASSERT_TRUE(before.sa_handler == after.sa_handler);
}

/* True if the stderr file named in a command (" 2>'<path>'") still exists. */
static bool stderr_file_left(const std::string &cmd) {
    size_t p = cmd.find(" 2>'");
    if (p == std::string::npos)
        return false;
    size_t e = cmd.find('\'', p + 4);
    struct stat st;
    return stat(cmd.substr(p + 4, e - p - 4).c_str(), &st) == 0;
}

void test_nv_read_returns_raw_bytes() {
    reset_env();
    std::string secret = "0123456789abcdefghijklmnopqrstuv";   /* 32 bytes */
    setenv("MOCK_POPEN_DATA", secret.c_str(), 1);
    setenv("MOCK_PCLOSE_RC", "0", 1);
    TPMPassphraseGenerator g;
    std::string data;
    ASSERT_TRUE(NV::read(g, data));
    ASSERT_EQ(data, secret);
    /* stderr goes to a private temporary file, not into the data */
    std::string cmd = mock_get_last_popen_cmd();
    ASSERT_EQ(cmd.substr(0, cmd.find(" 2>")),
              std::string("timeout 5s tpm2_nvread 0x01800001 -C o "
                          "-P file:/etc/platform/.tpm_owner_auth -s 32 "
                          "-T tabrmd:"));
    ASSERT_STR_CONTAINS(cmd.c_str(), " 2>'/tmp/luks-fs-mgr-tpm.");
    ASSERT_STR_NOT_CONTAINS(cmd.c_str(), "2>&1");
    ASSERT_TRUE(!stderr_file_left(cmd));
    ASSERT_STR_NOT_CONTAINS(mock_get_last_syslog_msg(), "0123456789");
}

void test_nv_read_warning_on_stderr_is_not_mixed_in() {
    /* a successful read with a warning on stderr: not retried, data intact */
    reset_env();
    std::string secret = "0123456789abcdefghijklmnopqrstuv";
    setenv("MOCK_POPEN_DATA", secret.c_str(), 1);
    setenv("MOCK_POPEN_STDERR_SEQ",
           "WARNING:tcti:src/tss2-tcti/tcti-tabrmd.c:1:x() something\n", 1);
    setenv("MOCK_PCLOSE_RC", "0", 1);
    TPMPassphraseGenerator g;
    std::string data;
    ASSERT_TRUE(NV::read(g, data));
    ASSERT_EQ(data, secret);
    ASSERT_EQ(mock_get_popen_count(), 1);
    ASSERT_TRUE(!stderr_file_left(mock_get_last_popen_cmd()));
}

void test_nv_read_failure_takes_the_error_line_from_stderr() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "", 1);                  /* nothing on stdout */
    setenv("MOCK_POPEN_STDERR_SEQ", ERR_BAD_AUTH, 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    std::string data = "stale";
    ASSERT_FALSE(NV::read(g, data));
    ASSERT_TRUE(data.empty());
    ASSERT_STR_CONTAINS(NV::lastError(g).c_str(), "Esys_NV_Read(0x9A2)");
    ASSERT_TRUE(!stderr_file_left(mock_get_last_popen_cmd()));
}

void test_nv_read_wrong_size_fails_without_logging_bytes() {
    const char *outs[] = {
        "0123456789abcdefghijklmnopqrstu",                  /* 31 */
        "0123456789abcdefghijklmnopqrstuvw",                /* 33 */
        "x\n0123456789abcdefghijklmnopqrstuv",              /* 34 */
    };
    for (size_t i = 0; i < 3; ++i) {
        reset_env();
        setenv("MOCK_POPEN_DATA", outs[i], 1);
        setenv("MOCK_PCLOSE_RC", "0", 1);
        TPMPassphraseGenerator g;
        std::string data = "stale";
        ASSERT_FALSE(NV::read(g, data));
        ASSERT_TRUE(data.empty());
        ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "bytes, expected 32");
        ASSERT_STR_NOT_CONTAINS(mock_get_last_syslog_msg(), "0123456789");
    }
}

void test_nv_read_auth_failure_logs_code() {
    reset_env();
    setenv("MOCK_POPEN_DATA", ERR_BAD_AUTH, 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    std::string data = "stale";
    ASSERT_FALSE(NV::read(g, data));
    ASSERT_TRUE(data.empty());
    ASSERT_EQ(mock_get_last_syslog_priority(), 4);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Esys_NV_Read(0x9A2)");
}

void test_nv_remove_command() {
    reset_env();
    setenv("MOCK_POPEN_DATA", "\n", 1);
    setenv("MOCK_PCLOSE_RC", "0", 1);
    TPMPassphraseGenerator g;
    ASSERT_TRUE(g.removeNVIndex());
    ASSERT_EQ(std::string(mock_get_last_popen_cmd()),
              std::string("timeout 5s tpm2_nvundefine 0x01800001 -C o "
                          "-P file:/etc/platform/.tpm_owner_auth "
                          "-T tabrmd: 2>&1"));
}

void test_nv_remove_failure() {
    reset_env();
    setenv("MOCK_POPEN_DATA",
           "ERROR: Esys_NV_UndefineSpace(0x9A2) - tpm:session(1):"
           "authorization failure without DA implications\n", 1);
    setenv("MOCK_PCLOSE_RC", "256", 1);
    TPMPassphraseGenerator g;
    ASSERT_FALSE(g.removeNVIndex());
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "0x9A2");
}

/* ── Sealing flow: sealNewPassphrase / generatePassphrase ── */

/* Outputs for MOCK_POPEN_SEQ ("|" separates calls, so no "|" inside). */
static const char *OUT_UNDEFINED =
    "ERROR: Esys_TR_FromTPMPublic(0x18B) - tpm:handle(1):the handle is not "
    "correct for the use\nERROR: Unable to run tpm2_nvreadpublic\n";
static const char *OUT_NV_DEFINED =
    "ERROR: Esys_NV_DefineSpace(0x14C) - tpm:error(2.0): NV Index or "
    "persistent object already defined\n";
static const char *OUT_BAD_AUTH_DEFINE =
    "ERROR: Esys_NV_DefineSpace(0x9A2) - tpm:session(1):authorization "
    "failure without DA implications\n";
static const char *OUT_BAD_AUTH_UNDEFINE =
    "ERROR: Esys_NV_UndefineSpace(0x9A2) - tpm:session(1):authorization "
    "failure without DA implications\n";
static const char *OUT_OK = "\n";
static const char *AUTH_HEX = "0123456789abcdef0123456789abcdef";

/* A generator whose owner-auth file is a temporary 32-hex-character file. */
struct SealFixture {
    TPMPassphraseGenerator g;
    std::string authPath;
    SealFixture() {
        authPath = write_temp_file(AUTH_HEX, 0400);
        NV::setAuthFile(g, authPath);
    }
    ~SealFixture() { unlink(authPath.c_str()); }
};

static std::string seq(std::initializer_list<std::string> parts) {
    std::string out;
    for (const std::string &p : parts) {
        if (!out.empty())
            out += "|";
        out += p;
    }
    return out;
}

static void set_calls(const std::string &outputs, const char *rcs) {
    reset_env();
    setenv("MOCK_POPEN_SEQ", outputs.c_str(), 1);
    setenv("MOCK_PCLOSE_SEQ", rcs, 1);
}

static std::string ours() { return nv_public("0x20020002", "32"); }
static std::string foreign() { return nv_public("0x40004", "32"); }

void test_seal_absent_defines_and_writes() {
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_OK}), "256,0");
    std::string p = "old";
    ASSERT_TRUE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(p.size(), (size_t)TPM_PASSPHRASE_SIZE);
    ASSERT_EQ(mock_get_popen_count(), 2);          /* readpublic, define */
    ASSERT_EQ(mock_get_system_count(), 1);         /* write through stdin */
    /* the passphrase went to tpm2_nvwrite on stdin, not on a command line */
    ASSERT_EQ(mock_get_last_popen_input_len(), (size_t)TPM_PASSPHRASE_SIZE);
    ASSERT_EQ(std::string(mock_get_last_popen_input(),
                          mock_get_last_popen_input_len()), p);
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(), "tpm2_nvwrite 0x01800001");
    ASSERT_STR_CONTAINS(mock_get_last_system_cmd(),
                        ("-P file:" + f.authPath).c_str());
    ASSERT_EQ(mock_get_last_syslog_priority(), 6);             /* LOG_INFO */
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "Sealed a new passphrase");
    ASSERT_EQ(mock_get_syslog_count_at(3), 0);                /* no LOG_ERR */
}

void test_seal_absent_also_with_vault() {
    /* An absent index is defined whether or not a vault exists. */
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_OK}), "256,0");
    std::string p;
    ASSERT_TRUE(f.g.sealNewPassphrase(p, true));
    ASSERT_EQ(p.size(), (size_t)TPM_PASSPHRASE_SIZE);
}

void test_seal_two_seals_differ() {
    SealFixture f;
    std::string a, b;
    set_calls(seq({OUT_UNDEFINED, OUT_OK}), "256,0");
    ASSERT_TRUE(f.g.sealNewPassphrase(a, false));
    set_calls(seq({OUT_UNDEFINED, OUT_OK}), "256,0");
    ASSERT_TRUE(f.g.sealNewPassphrase(b, false));
    ASSERT_TRUE(a != b);
}

void test_seal_owner_auth_missing() {
    TPMPassphraseGenerator g;
    NV::setAuthFile(g, "/tmp/tpm_utils_no_such_auth_file");
    reset_env();
    std::string p = "old";
    ASSERT_FALSE(g.sealNewPassphrase(p, false));
    ASSERT_TRUE(p.empty());
    ASSERT_EQ(mock_get_popen_count(), 0);          /* TPM never contacted */
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "absent or unreadable");
}

void test_seal_unknown_leaves_index() {
    /* timeout, tpm2-abrmd unavailable, other response code */
    const char *outs[] = { "\n", "ERROR: Could not load tcti\n",
                           "ERROR: Esys_TR_FromTPMPublic(0x921) - x\n" };
    const char *rcs[] = { "31744", "256", "256" };
    for (size_t i = 0; i < 3; ++i) {
        SealFixture f;
        set_calls(outs[i], rcs[i]);
        std::string p;
        ASSERT_FALSE(f.g.sealNewPassphrase(p, false));
        ASSERT_TRUE(p.empty());
        ASSERT_EQ(mock_get_popen_count(), 1);      /* the check only */
        ASSERT_EQ(mock_get_system_count(), 0);     /* nothing written */
        ASSERT_EQ(mock_get_last_syslog_priority(), 3);
        ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "is unknown");
        ASSERT_EQ(mock_get_sleep_count(), 0);      /* not retried */
    }
}

void test_seal_foreign_leaves_index() {
    SealFixture f;
    set_calls(foreign(), "0");
    std::string p;
    ASSERT_FALSE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(mock_get_popen_count(), 1);
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "in use by something");
}

void test_seal_ours_with_vault_leaves_index() {
    SealFixture f;
    set_calls(ours(), "0");
    std::string p;
    ASSERT_FALSE(f.g.sealNewPassphrase(p, true));
    ASSERT_EQ(mock_get_popen_count(), 1);          /* no undefine, no define */
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "a vault may need it");
}

void test_generate_passphrase_keeps_index_of_ours() {
    /* generatePassphrase() assumes a vault may exist. */
    SealFixture f;
    set_calls(ours(), "0");
    std::string p;
    ASSERT_FALSE(f.g.generatePassphrase(p));
    ASSERT_EQ(mock_get_popen_count(), 1);
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), "nvundefine");
}

void test_generate_passphrase_seals_when_absent() {
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_OK}), "256,0");
    std::string p;
    ASSERT_TRUE(f.g.generatePassphrase(p));
    ASSERT_EQ(p.size(), (size_t)TPM_PASSPHRASE_SIZE);
}

void test_seal_ours_without_vault_reclaims() {
    SealFixture f;
    set_calls(seq({ours(), OUT_OK, OUT_OK}), "0,0,0");
    std::string p;
    ASSERT_TRUE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(mock_get_popen_count(), 3);          /* check, undefine, define */
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(), "tpm2_nvdefine");
    ASSERT_EQ(mock_get_system_count(), 1);
    ASSERT_EQ(p.size(), (size_t)TPM_PASSPHRASE_SIZE);
}

void test_seal_reclaim_remove_rejected() {
    SealFixture f;
    set_calls(seq({ours(), OUT_BAD_AUTH_UNDEFINE}), "0,256");
    std::string p;
    ASSERT_FALSE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(mock_get_popen_count(), 2);          /* no define after it */
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(), "tpm2_nvundefine");
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "could not remove");
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "0x9A2");
}

void test_seal_nv_defined_rechecks_and_reclaims() {
    /* Absent at the check, then the define finds it defined. */
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_NV_DEFINED, ours(), OUT_OK, OUT_OK}),
              "256,256,0,0,0");
    std::string p;
    ASSERT_TRUE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(mock_get_popen_count(), 5);
    ASSERT_EQ(mock_get_syslog_count_at(4) >= 1, true);  /* the warning */
}

void test_seal_nv_defined_then_foreign() {
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_NV_DEFINED, foreign()}), "256,256,0");
    std::string p;
    ASSERT_FALSE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(mock_get_popen_count(), 3);
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "in use by something");
}

void test_seal_nv_defined_with_vault_leaves_index() {
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_NV_DEFINED, ours()}), "256,256,0");
    std::string p;
    ASSERT_FALSE(f.g.sealNewPassphrase(p, true));
    ASSERT_EQ(mock_get_popen_count(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "a vault may need it");
}

void test_seal_nv_defined_twice_stops() {
    /* Not retried blindly: one re-check, then stop. */
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_NV_DEFINED, OUT_UNDEFINED,
                   OUT_NV_DEFINED}), "256,256,256,256");
    std::string p;
    ASSERT_FALSE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(mock_get_popen_count(), 4);
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "0x14C");
}

void test_seal_define_rejected_not_rechecked() {
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_BAD_AUTH_DEFINE}), "256,256");
    std::string p;
    ASSERT_FALSE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(mock_get_popen_count(), 2);
    ASSERT_EQ(mock_get_system_count(), 0);
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "could not define");
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "0x9A2");
}

void test_seal_write_failure_removes_index() {
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_OK, OUT_OK}), "256,0,0");
    setenv("MOCK_SYSTEM_RC", "256", 1);            /* tpm2_nvwrite fails */
    std::string p = "old";
    ASSERT_FALSE(f.g.sealNewPassphrase(p, false));
    ASSERT_TRUE(p.empty());
    ASSERT_EQ(mock_get_popen_count(), 3);          /* ... and undefine */
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(), "tpm2_nvundefine");
    ASSERT_TRUE(mock_get_syslog_count_at(3) >= 1);
}

void test_seal_write_failure_remove_failure_logged() {
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_OK, OUT_BAD_AUTH_UNDEFINE}), "256,0,256");
    setenv("MOCK_SYSTEM_RC", "256", 1);
    std::string p;
    ASSERT_FALSE(f.g.sealNewPassphrase(p, false));
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "after the failure");
}

void test_seal_secrets_not_logged() {
    SealFixture f;
    set_calls(seq({OUT_UNDEFINED, OUT_OK}), "256,0");
    std::string p;
    ASSERT_TRUE(f.g.sealNewPassphrase(p, false));
    ASSERT_STR_NOT_CONTAINS(mock_get_last_syslog_msg(), AUTH_HEX);
    ASSERT_STR_NOT_CONTAINS(mock_get_last_popen_cmd(), AUTH_HEX);
    ASSERT_STR_NOT_CONTAINS(mock_get_last_system_cmd(), AUTH_HEX);
}

/* ── Unsealing flow: unsealPassphrase ── */

static const std::string NV_DATA(TPM_NV_SIZE, 'A');

static std::string nv_read_error(const char *rc) {
    return std::string("ERROR: Esys_NV_Read(") + rc + ") - tpm:x\n"
           "ERROR: Unable to run tpm2_nvread\n";
}

void test_unseal_first_attempt() {
    SealFixture f;
    set_calls(NV_DATA, "0");
    std::string p;
    ASSERT_TRUE(f.g.unsealPassphrase(p));
    ASSERT_EQ(p, NV_DATA);
    ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::Unsealed);
    ASSERT_EQ(mock_get_popen_count(), 1);
    ASSERT_EQ(mock_get_sleep_count(), 0);
    ASSERT_STR_CONTAINS(mock_get_last_popen_cmd(),
                        ("tpm2_nvread 0x01800001 -C o -P file:" +
                         f.authPath + " -s 32").c_str());
}

void test_unseal_owner_auth_missing_no_read() {
    TPMPassphraseGenerator g;
    NV::setAuthFile(g, "/tmp/tpm_utils_no_such_auth_file");
    reset_env();
    std::string p = "old";
    ASSERT_FALSE(g.unsealPassphrase(p));
    ASSERT_TRUE(p.empty());
    ASSERT_TRUE(g.lastUnsealResult() == UnsealResult::OwnerAuthMissing);
    ASSERT_EQ(mock_get_popen_count(), 0);
    ASSERT_EQ(mock_get_last_syslog_priority(), 3);
}

void test_unseal_auth_rejection_not_retried() {
    /* BAD_AUTH and AUTH_FAIL from the TPM, any session/parameter bits */
    const char *codes[] = { "0x9A2", "0x98E", "0xA2", "0x8E", "0x9E2",
                            "0xFA2", "0x9a2" };
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i) {
        SealFixture f;
        set_calls(nv_read_error(codes[i]), "256");
        std::string p;
        ASSERT_FALSE(f.g.unsealPassphrase(p));
        ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::OwnerAuthRejected);
        ASSERT_EQ(mock_get_popen_count(), 1);
        ASSERT_EQ(mock_get_sleep_count(), 0);
        ASSERT_EQ(mock_get_syslog_count_at(2), 0);        /* no LOG_CRIT */
        ASSERT_EQ(mock_get_last_syslog_priority(), 3);
        ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "rejected the owner");
    }
}

void test_unseal_lookalikes_are_retried() {
    /* other layers, format-zero, lockout, other numbers: generic */
    const char *codes[] = { "0x7000E", "0xB0022", "0xA00A2", "0x22", "0xE",
                            "0x921", "0x98F", "0x1000009A2", "0x18B" };
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i) {
        SealFixture f;
        set_calls(nv_read_error(codes[i]), "256");
        std::string p;
        ASSERT_FALSE(f.g.unsealPassphrase(p));
        ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::TpmFailure);
        ASSERT_EQ(mock_get_popen_count(), TPM_MAX_RETRIES);
    }
}

void test_unseal_retries_then_succeeds() {
    SealFixture f;
    set_calls(seq({"\n", nv_read_error("0x921"), NV_DATA}), "31744,256,0");
    std::string p;
    ASSERT_TRUE(f.g.unsealPassphrase(p));
    ASSERT_EQ(p, NV_DATA);
    ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::Unsealed);
    ASSERT_EQ(mock_get_popen_count(), 3);
    ASSERT_EQ(mock_get_sleep_count(), 2);
    ASSERT_EQ(mock_get_sleep_total(), (unsigned)(2 * TPM_RETRY_DELAY_SECS));
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "on attempt 3");
}

void test_unseal_all_attempts_fail_crit() {
    SealFixture f;
    set_calls("\n", "31744");                       /* every read times out */
    std::string p = "old";
    ASSERT_FALSE(f.g.unsealPassphrase(p));
    ASSERT_TRUE(p.empty());
    ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::TpmFailure);
    ASSERT_EQ(mock_get_popen_count(), TPM_MAX_RETRIES);
    ASSERT_EQ(mock_get_sleep_count(), TPM_MAX_RETRIES - 1);
    ASSERT_EQ(mock_get_syslog_count_at(2), 1);              /* one LOG_CRIT */
    ASSERT_EQ(mock_get_last_syslog_priority(), 2);
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "after 3 attempts");
    ASSERT_STR_CONTAINS(mock_get_last_syslog_msg(), "timed out after 5");
    /* the retries are logged with the attempt number */
    ASSERT_TRUE(mock_get_syslog_count_at(4) >= TPM_MAX_RETRIES - 1);
    /* nothing else ran: no cryptsetup, so no recoverVault-style retry */
    ASSERT_EQ(mock_get_system_count(), 0);
}

void test_unseal_wrong_size_is_generic() {
    SealFixture f;
    set_calls("short\n", "0");
    std::string p;
    ASSERT_FALSE(f.g.unsealPassphrase(p));
    ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::TpmFailure);
    ASSERT_EQ(mock_get_popen_count(), TPM_MAX_RETRIES);
    ASSERT_STR_NOT_CONTAINS(mock_get_last_syslog_msg(), "short");
}

void test_unseal_no_code_is_generic() {
    SealFixture f;
    set_calls("ERROR: something without a code\n", "256");
    std::string p;
    ASSERT_FALSE(f.g.unsealPassphrase(p));
    ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::TpmFailure);
    ASSERT_EQ(mock_get_popen_count(), TPM_MAX_RETRIES);
}

void test_unseal_result_reset_on_next_call() {
    SealFixture f;
    set_calls(nv_read_error("0x9A2"), "256");
    std::string p;
    ASSERT_FALSE(f.g.unsealPassphrase(p));
    ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::OwnerAuthRejected);
    set_calls(NV_DATA, "0");
    ASSERT_TRUE(f.g.unsealPassphrase(p));
    ASSERT_TRUE(f.g.lastUnsealResult() == UnsealResult::Unsealed);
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
    test_owner_auth_trailing_newline_not_stripped();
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

    test_run_tpm_cmd_adds_timeout_and_stderr();
    test_run_tpm_cmd_failure_clears_output();
    test_run_tpm_cmd_prefers_tool_error_line();
    test_run_tpm_cmd_timeout_and_missing_tool();
    test_run_tpm_cmd_popen_fails_and_signal();
    test_run_tpm_cmd_error_line_sanitized_and_truncated();
    test_nv_check_ours();
    test_nv_check_ours_ignores_written_bit();
    test_nv_check_absent_only_on_0x18B();
    test_nv_check_unknown_when_tpm_not_asked();
    test_nv_check_unknown_when_resource_manager_down();
    test_nv_check_unknown_on_other_response_codes();
    test_nv_check_response_code_not_kept_between_calls();
    test_nv_check_foreign_wrong_size();
    test_nv_check_foreign_wrong_attributes();
    test_nv_check_unparseable_is_unknown();
    test_nv_define_command();
    test_nv_define_failure_logs_code();
    test_nv_write_data_on_stdin();
    test_nv_write_refuses_wrong_size();
    test_nv_write_failure_and_timeout();
    test_nv_write_popen_fails();
    test_nv_write_restores_sigpipe_handler();
    test_nv_read_returns_raw_bytes();
    test_nv_read_warning_on_stderr_is_not_mixed_in();
    test_nv_read_failure_takes_the_error_line_from_stderr();
    test_nv_read_wrong_size_fails_without_logging_bytes();
    test_nv_read_auth_failure_logs_code();
    test_nv_remove_command();
    test_nv_remove_failure();
    test_seal_absent_defines_and_writes();
    test_seal_absent_also_with_vault();
    test_seal_two_seals_differ();
    test_seal_owner_auth_missing();
    test_seal_unknown_leaves_index();
    test_seal_foreign_leaves_index();
    test_seal_ours_with_vault_leaves_index();
    test_generate_passphrase_keeps_index_of_ours();
    test_generate_passphrase_seals_when_absent();
    test_seal_ours_without_vault_reclaims();
    test_seal_reclaim_remove_rejected();
    test_seal_nv_defined_rechecks_and_reclaims();
    test_seal_nv_defined_then_foreign();
    test_seal_nv_defined_with_vault_leaves_index();
    test_seal_nv_defined_twice_stops();
    test_seal_define_rejected_not_rechecked();
    test_seal_write_failure_removes_index();
    test_seal_write_failure_remove_failure_logged();
    test_seal_secrets_not_logged();
    test_unseal_first_attempt();
    test_unseal_owner_auth_missing_no_read();
    test_unseal_auth_rejection_not_retried();
    test_unseal_lookalikes_are_retried();
    test_unseal_retries_then_succeeds();
    test_unseal_all_attempts_fail_crit();
    test_unseal_wrong_size_is_generic();
    test_unseal_no_code_is_generic();
    test_unseal_result_reset_on_next_call();

    std::cout << "\n=== TPM utility test results ===" << std::endl;
    std::cout << "Tests run:    " << tests_run << std::endl;
    std::cout << "Tests passed: " << tests_passed << std::endl;
    std::cout << "Tests failed: " << tests_failed << std::endl;
    std::cout << "================================" << std::endl;
    return tests_failed > 0 ? 1 : 0;
}
