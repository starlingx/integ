/*
 * Copyright (c) 2026 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * RapidCheck property tests for the TPM passphrase support in
 * PassphraseGenerator.cpp.
 *
 *   Property 1: TPM Detection Determines Correct Mechanism
 *               (Requirements 1.1, 1.2, 1.3)
 *   Property 3: Passphrase Length Invariant (Requirements 2.1, 6.3)
 *
 * Linked directly with mock_system.o, which replaces popen() and pclose()
 * so no real command runs. Built and run by run_cpp_tests.sh only when
 * RapidCheck is installed.
 */
#include <rapidcheck.h>

#include <cstdlib>
#include <iostream>
#include <string>
#include "../../filesystem/luks/src/encryption/PassphraseGenerator.h"
#include "../../filesystem/luks/src/encryption/TpmConstants.h"

extern "C" void mock_reset_counts();
extern "C" const char *mock_get_last_popen_cmd();

class TPMPassphraseGeneratorTestAccess {
 public:
    static bool random(TPMPassphraseGenerator &g, std::string &b, int n) {
        return g.generateRandomBytes(b, n);
    }
};

static void reset_env() {
    unsetenv("MOCK_POPEN_NULL");
    unsetenv("MOCK_POPEN_SEQ");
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
        "Property 1: detectTPM() is true iff the resource manager responds",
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
        "Property 3: generateRandomBytes() gives exactly 32 bytes",
        [] {
            TPMPassphraseGenerator g;
            std::string bytes = *rc::gen::arbitrary<std::string>();
            RC_ASSERT(TPMPassphraseGeneratorTestAccess::random(
                          g, bytes, TPM_PASSPHRASE_SIZE));
            RC_ASSERT(bytes.size() ==
                      static_cast<size_t>(TPM_PASSPHRASE_SIZE));
        });
    bool any = rc::check(
        "Property 3: generateRandomBytes() gives exactly the bytes asked for",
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

int main() {
    int failed = 0;
    if (!property1_detection())
        failed++;
    if (!property3_length())
        failed++;
    reset_env();

    std::cout << "\n=== TPM property test results ===" << std::endl;
    std::cout << "Properties failed: " << failed << std::endl;
    std::cout << "=================================" << std::endl;
    return failed > 0 ? 1 : 0;
}
