/*
 * Copyright (c) 2026 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * RapidCheck property tests for the TPM passphrase support in
 * PassphraseGenerator.cpp.
 *
 *   - TPM detection: detectTPM() is true iff the resource manager
 *     responds within its bound
 *   - Passphrase length: the random passphrase has the exact size
 *   - Bounded unseal retry: at most 3 attempts, an owner-auth rejection
 *     is not retried, and a final failure is logged at LOG_CRIT
 *
 * Linked directly with mock_system.o, which replaces popen() and pclose()
 * so no real command runs. Built and run by run_cpp_tests.sh only when
 * RapidCheck is installed.
 */
#include <rapidcheck.h>

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include "../../filesystem/luks/src/encryption/PassphraseGenerator.h"
#include "../../filesystem/luks/src/encryption/TpmConstants.h"

extern "C" void mock_reset_counts();
extern "C" const char *mock_get_last_popen_cmd();
extern "C" int mock_get_popen_count();
extern "C" int mock_get_system_count();
extern "C" int mock_get_sleep_count();
extern "C" int mock_get_syslog_count_at(int priority);

class TPMPassphraseGeneratorTestAccess {
 public:
    static bool random(TPMPassphraseGenerator &g, std::string &b, int n) {
        return g.generateRandomBytes(b, n);
    }
    static void setAuthFile(TPMPassphraseGenerator &g, const std::string &p) {
        g.ownerAuthFile_ = p;
    }
};

static void reset_env() {
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");
    unsetenv("MOCK_POPEN_STDERR_SEQ");
    unsetenv("MOCK_POPEN_DATA");
    unsetenv("MOCK_PCLOSE_SEQ");
    unsetenv("MOCK_PCLOSE_RC");
    mock_reset_counts();
}

// One simulated result of "timeout 10s tpm2_getcap ... -T tabrmd:".
struct TpmProbeResult {
    bool popenFails;   // the command could not be started
    bool signaled;     // ended by a signal instead of exiting
    int code;          // exit code, or the signal number
    std::string output;
};

static rc::Gen<TpmProbeResult> genProbeResult() {
    // Exit codes that matter (0 success, 1 tool error, 124 timeout,
    // 127 not installed) are weighted up; any other code is possible.
    rc::Gen<int> exitCode = rc::gen::weightedOneOf<int>({
        {4, rc::gen::just(0)},
        {2, rc::gen::just(1)},
        {2, rc::gen::just(124)},
        {1, rc::gen::just(127)},
        {3, rc::gen::inRange(0, 256)},
    });
    // Printable output without NUL (the mock serves it as a C string).
    rc::Gen<std::string> output = rc::gen::container<std::string>(
        rc::gen::inRange<char>(' ', '~'));
    return rc::gen::build<TpmProbeResult>(
        rc::gen::set(&TpmProbeResult::popenFails,
                     rc::gen::weightedElement<bool>({{9, false}, {1, true}})),
        rc::gen::set(&TpmProbeResult::signaled,
                     rc::gen::weightedElement<bool>({{9, false}, {1, true}})),
        rc::gen::set(&TpmProbeResult::code, exitCode),
        rc::gen::set(&TpmProbeResult::output, output));
}

static bool property1_detection() {
    return rc::check(
        "TPM detection: detectTPM() is true iff the resource manager responds",
        [] {
            TpmProbeResult r = *genProbeResult();
            reset_env();
            int status;
            if (r.signaled)
                status = 1 + (r.code % 31);         // WIFSIGNALED
            else
                status = (r.code & 0xff) << 8;      // WIFEXITED, exit code
            if (r.popenFails)
                setenv("MOCK_POPEN_NULL", "1", 1);
            setenv("MOCK_POPEN_DATA",
                   r.output.empty() ? "\n" : r.output.c_str(), 1);
            setenv("MOCK_PCLOSE_RC", std::to_string(status).c_str(), 1);

            bool responded = !r.popenFails && !r.signaled &&
                             (r.code & 0xff) == 0;
            TPMPassphraseGenerator g;
            RC_ASSERT(g.detectTPM() == responded);
            // Always the bounded probe through the resource manager.
            if (!r.popenFails)
                RC_ASSERT(std::string(mock_get_last_popen_cmd()) ==
                          "timeout 10s tpm2_getcap properties-fixed "
                          "-T tabrmd: 2>&1");
        });
}

static bool property3_length() {
    bool fixed = rc::check(
        "Passphrase length: generateRandomBytes() gives exactly 32 bytes",
        [] {
            TPMPassphraseGenerator g;
            std::string bytes = *rc::gen::arbitrary<std::string>();
            RC_ASSERT(TPMPassphraseGeneratorTestAccess::random(
                          g, bytes, TPM_PASSPHRASE_SIZE));
            RC_ASSERT(bytes.size() ==
                      static_cast<size_t>(TPM_PASSPHRASE_SIZE));
        });
    bool any = rc::check(
        "Passphrase length: generateRandomBytes() gives exactly the bytes "
        "asked for",
        [] {
            int count = *rc::gen::inRange(1, 4097);
            TPMPassphraseGenerator g;
            std::string bytes;
            RC_ASSERT(TPMPassphraseGeneratorTestAccess::random(g, bytes,
                                                               count));
            RC_ASSERT(bytes.size() == static_cast<size_t>(count));
        });
    return fixed && any;
}

// One simulated result of "timeout 5s tpm2_nvread ...".
enum class ReadKind { Ok, Timeout, AuthRejection, OtherCode, NoCode };
struct NvReadResult {
    ReadKind kind;
    uint32_t code;      // response code for AuthRejection / OtherCode
};

static rc::Gen<NvReadResult> genReadResult() {
    // An owner-auth rejection: BAD_AUTH or AUTH_FAIL with any parameter
    // bit and handle/session number.
    rc::Gen<uint32_t> rejection = rc::gen::apply(
        [](bool badAuth, bool pbit, uint32_t n) {
            return 0x080u | (badAuth ? 0x022u : 0x00Eu) | (pbit ? 0x040u : 0u) |
                   ((n & 0xFu) << 8);
        },
        rc::gen::arbitrary<bool>(), rc::gen::arbitrary<bool>(),
        rc::gen::inRange<uint32_t>(0, 16));
    // Any other code: from a software layer, format-zero, or another
    // format-one number (lockout 0x921, ...).
    rc::Gen<uint32_t> other = rc::gen::oneOf(
        rc::gen::map(rc::gen::inRange<uint32_t>(1, 0x100),
                     [](uint32_t layer) { return (layer << 16) | 0x0Eu; }),
        rc::gen::inRange<uint32_t>(1, 0x80),
        rc::gen::suchThat(rc::gen::inRange<uint32_t>(0x80, 0x1000),
                          [](uint32_t c) {
                              uint32_t n = c & 0x3Fu;
                              return (c & 0x80u) && n != 0x22u && n != 0x0Eu;
                          }));
    return rc::gen::oneOf(
        rc::gen::just(NvReadResult{ReadKind::Ok, 0}),
        rc::gen::just(NvReadResult{ReadKind::Timeout, 0}),
        rc::gen::just(NvReadResult{ReadKind::NoCode, 0}),
        rc::gen::map(rejection, [](uint32_t c) {
            return NvReadResult{ReadKind::AuthRejection, c}; }),
        rc::gen::map(other, [](uint32_t c) {
            return NvReadResult{ReadKind::OtherCode, c}; }));
}

static std::string hexCode(uint32_t c) {
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%X", c);
    return buf;
}

static bool property6_retry() {
    // Owner-auth file in the platform format (32 hex characters).
    char path[] = "/tmp/tpm_props_auth.XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return false;
    (void)!write(fd, "0123456789abcdef0123456789abcdef", 32);
    close(fd);
    const std::string authFile = path;
    const std::string nvData(TPM_NV_SIZE, 'A');

    bool ok = rc::check(
        "Bounded unseal retry: at most 3 attempts, never retries an "
        "owner-auth rejection and ends in LOG_CRIT without recoverVault",
        [&] {
            std::vector<NvReadResult> results =
                *rc::gen::container<std::vector<NvReadResult>>(
                    TPM_MAX_RETRIES, genReadResult());
            std::string outs, rcs;
            for (size_t i = 0; i < results.size(); ++i) {
                const NvReadResult &r = results[i];
                std::string out;
                int status = 0;
                switch (r.kind) {
                case ReadKind::Ok:
                    out = nvData;
                    status = 0;
                    break;
                case ReadKind::Timeout:
                    out = "\n";
                    status = 124 << 8;
                    break;
                case ReadKind::NoCode:
                    out = "ERROR: Unable to run tpm2_nvread\n";
                    status = 1 << 8;
                    break;
                default:
                    out = "ERROR: Esys_NV_Read(" + hexCode(r.code) +
                          ") - tpm:x\n";
                    status = 1 << 8;
                    break;
                }
                outs += (i ? "|" : "") + out;
                rcs += (i ? "," : "") + std::to_string(status);
            }
            reset_env();
            setenv("MOCK_POPEN_SEQ", outs.c_str(), 1);
            setenv("MOCK_PCLOSE_SEQ", rcs.c_str(), 1);

            // Expected: stop at the first success or rejection, else
            // after TPM_MAX_RETRIES attempts.
            int attempts = 0;
            UnsealResult expect = UnsealResult::TpmFailure;
            for (size_t i = 0; i < results.size(); ++i) {
                attempts++;
                if (results[i].kind == ReadKind::Ok) {
                    expect = UnsealResult::Unsealed;
                    break;
                }
                if (results[i].kind == ReadKind::AuthRejection) {
                    expect = UnsealResult::OwnerAuthRejected;
                    break;
                }
            }

            TPMPassphraseGenerator g;
            TPMPassphraseGeneratorTestAccess::setAuthFile(g, authFile);
            std::string p;
            bool got = g.unsealPassphrase(p);

            RC_ASSERT(got == (expect == UnsealResult::Unsealed));
            RC_ASSERT(g.lastUnsealResult() == expect);
            RC_ASSERT(mock_get_popen_count() == attempts);
            RC_ASSERT(mock_get_popen_count() <= TPM_MAX_RETRIES);
            RC_ASSERT(mock_get_sleep_count() == attempts - 1);
            bool passphraseOk = got ? (p == nvData) : p.empty();
            RC_ASSERT(passphraseOk);
            // LOG_CRIT only after the last attempt of a generic failure.
            RC_ASSERT(mock_get_syslog_count_at(2) ==
                      (expect == UnsealResult::TpmFailure ? 1 : 0));
            // Nothing else runs: no cryptsetup, so no recoverVault.
            RC_ASSERT(mock_get_system_count() == 0);
        });
    unlink(path);
    return ok;
}

int main() {
    int failed = 0;
    if (!property1_detection())
        failed++;
    if (!property3_length())
        failed++;
    if (!property6_retry())
        failed++;
    reset_env();

    std::cout << "\n=== TPM property test results ===" << std::endl;
    std::cout << "Properties failed: " << failed << std::endl;
    std::cout << "=================================" << std::endl;
    return failed > 0 ? 1 : 0;
}
