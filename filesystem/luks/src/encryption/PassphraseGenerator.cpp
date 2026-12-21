/*
 * Copyright (c) 2023,2026 Wind River Systems, Inc.
*
* SPDX-License-Identifier: Apache-2.0
*
 */

/**
  * @SourceFile
  * Passphrase Generator.
  *
  */

#include <string>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>
#include "PassphraseGenerator.h"
#include "TpmConstants.h"
using namespace std;

// An owner auth is at most one hash digest (64 bytes); anything much larger
// is not a valid owner-auth file.
static const off_t MAX_OWNER_AUTH_FILE_BYTES = 1024;

// Upper bound for readRandomBytes(); the passphrase is TPM_PASSPHRASE_SIZE.
static const int MAX_RANDOM_BYTES = 4096;

/* ***********************************************************************
 *
 * Name       : logMsg
 *
 * Description: Writes one message to syslog the same way luks-fs-mgr.cpp
 *              does (ident luks-fs-mgr, facility LOG_DAEMON), so these
 *              messages land in daemon.log. Never pass a secret.
 *
 * ************************************************************************/
static void logMsg(int priority, const string &message) {
    openlog("luks-fs-mgr", LOG_PID | LOG_NDELAY, LOG_DAEMON);
    syslog(priority, "%s", message.c_str());
}

/* ***********************************************************************
 *
 * Name       : runCmd
 *
 * Description: Helper function to execute a shell command and capture
 *              its stdout output. Strips the trailing newline.
 *
 * ************************************************************************/
static bool runCmd(const string &cmd, string &result) {
    const int MAX_BUF = 256;
    char buf[MAX_BUF];
    result = "";

    FILE *fstream = popen(cmd.c_str(), "r");
    if (!fstream)
        return false;

    while (!feof(fstream)) {
        if (fgets(buf, MAX_BUF, fstream) != NULL)
            result.append(buf);
    }
    pclose(fstream);

    if (!result.empty())
        result = result.substr(0, result.size() - 1);
    return true;
}

/* ***********************************************************************
 *
 * Name       : sha256sumOfInput
 *
 * Description: Runs sha256sum directly (no shell), writes input to its
 *              stdin and returns its output with the trailing newline
 *              removed, for example "<64 hex digits>  -".
 *
 *              The HWID passphrase is SHA256 of hardware identifiers that
 *              only root can read. They were passed as
 *                  echo -n "<identifiers>" | sha256sum
 *              which put them on the "sh -c" command line, where any user
 *              could read them from the process list and compute the
 *              passphrase. Here they never appear on any command line.
 *
 *              The output is byte for byte what the old command gave, so
 *              existing vaults still open. The command is fixed, so no
 *              input reaches a shell.
 *
 * Returns    : true if sha256sum ran and exited 0.
 *
 * ************************************************************************/
static bool sha256sumOfInput(const string &input, string &result) {
    result.clear();
    int toChild[2];
    int fromChild[2];
    if (pipe(toChild) != 0)
        return false;
    if (pipe(fromChild) != 0) {
        close(toChild[0]);
        close(toChild[1]);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(toChild[0]);
        close(toChild[1]);
        close(fromChild[0]);
        close(fromChild[1]);
        return false;
    }
    if (pid == 0) {
        // child: stdin from toChild, stdout to fromChild
        dup2(toChild[0], STDIN_FILENO);
        dup2(fromChild[1], STDOUT_FILENO);
        close(toChild[0]);
        close(toChild[1]);
        close(fromChild[0]);
        close(fromChild[1]);
        execlp("sha256sum", "sha256sum", static_cast<char *>(NULL));
        _exit(127);
    }

    close(toChild[0]);
    close(fromChild[1]);

    // Do not die if sha256sum exits before reading all of its input.
    struct sigaction ignore;
    struct sigaction previous;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, &previous);

    bool wroteAll = true;
    size_t done = 0;
    while (done < input.size()) {
        ssize_t n = write(toChild[1], input.data() + done,
                          input.size() - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            wroteAll = false;
            break;
        }
        done += static_cast<size_t>(n);
    }
    close(toChild[1]);
    sigaction(SIGPIPE, &previous, NULL);

    char buf[256];
    for (;;) {
        ssize_t n = read(fromChild[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        result.append(buf, static_cast<size_t>(n));
    }
    close(fromChild[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            result.clear();
            return false;
        }
    }
    if (!wroteAll || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        result.clear();
        return false;
    }
    // Same trimming as runCmd(): drop the final character (the newline).
    if (!result.empty())
        result = result.substr(0, result.size() - 1);
    return true;
}

/* ***********************************************************************
 *
 * Name       : LegacyHWIDPassphraseGenerator
 *
 * Description: Legacy passphrase generator.
 *              Formula: SHA256(system-uuid + baseboard-serial + chassis-serial)
 *              Kept for backward compatibility during migration from stx 12
 *              and earlier.
 *
 * ************************************************************************/
class LegacyHWIDPassphraseGenerator : public PassphraseGenerator {
 public:
    bool generatePassphrase(string &shaPhrase) override {
        try {
            string system_uuid, baseboard_serial, chassis_serial;

            if (!runCmd("dmidecode -s system-uuid", system_uuid))
                throw runtime_error(
                    "system_uuid: Command execution failed.");
            if (!runCmd("dmidecode -s baseboard-serial-number",
                        baseboard_serial))
                throw runtime_error(
                    "baseboard-serial: Command execution failed.");
            if (!runCmd("dmidecode -s chassis-serial-number",
                        chassis_serial))
                throw runtime_error(
                    "chassis-serial: Command execution failed.");

            string concat_string = system_uuid + baseboard_serial +
                                   chassis_serial;

            bool hashed = sha256sumOfInput(concat_string, shaPhrase);
            clearSensitiveString(concat_string);
            clearSensitiveString(system_uuid);
            clearSensitiveString(baseboard_serial);
            clearSensitiveString(chassis_serial);
            if (!hashed)
                throw runtime_error("SHA256 execution failed.");

            return true;
        } catch (const exception &ex) {
            cerr << "Error: " << ex.what() << endl;
            return false;
        }
    }
};

/* ***********************************************************************
 *
 * Name       : HWIDSystemUUIDGenerator
 *
 * Description: New passphrase generator.
 *              Formula: SHA256(system-uuid)
 *              Only depends on the motherboard UUID, which is stable
 *              across chassis/baseboard swaps.
 *
 * ************************************************************************/
class HWIDSystemUUIDGenerator : public PassphraseGenerator {
 public:
    bool generatePassphrase(string &shaPhrase) override {
        try {
            string system_uuid;

            if (!runCmd("dmidecode -s system-uuid", system_uuid))
                throw runtime_error(
                    "system_uuid: Command execution failed.");

            bool hashed = sha256sumOfInput(system_uuid, shaPhrase);
            clearSensitiveString(system_uuid);
            if (!hashed)
                throw runtime_error("SHA256 execution failed.");

            return true;
        } catch (const exception &ex) {
            cerr << "Error: " << ex.what() << endl;
            return false;
        }
    }

    bool generateLegacyPassphrase(string &shaPhrase) override {
        LegacyHWIDPassphraseGenerator legacy;
        return legacy.generatePassphrase(shaPhrase);
    }
};


/* ***********************************************************************
 *
 * Name       : clearSensitiveString
 *
 * Description: Zero-fills the whole buffer of a string that held a secret
 *              through a volatile pointer, so the compiler cannot drop the
 *              stores as dead, then empties the string.
 *
 * ************************************************************************/
void clearSensitiveString(string &s) {
    size_t cap = s.capacity();
    if (cap > 0) {
        // Stays within the existing allocation, so no reallocation (and
        // no stray copy of the secret) happens here.
        s.resize(cap);
        volatile char *p = &s[0];
        for (size_t i = 0; i < cap; ++i)
            p[i] = 0;
    }
    s.clear();
}

/* ***********************************************************************
 *
 * Name       : writeToCommand
 *
 * Description: Starts cmd through popen() and writes input to its stdin,
 *              so the input never appears on a command line. SIGPIPE is
 *              ignored while writing, because the daemon must not die if
 *              the command exits before reading all of its input.
 *
 * Returns    : false if the command could not be started. Otherwise
 *              true, with status set to the pclose() status and wroteAll
 *              telling whether all of input was written.
 *
 * ************************************************************************/
static bool writeToCommand(const string &cmd, const string &input,
                           int &status, bool &wroteAll) {
    struct sigaction ignore;
    struct sigaction previous;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, &previous);

    bool started = false;
    status = -1;
    wroteAll = false;
    FILE *pipeToChild = popen(cmd.c_str(), "w");
    if (pipeToChild) {
        started = true;
        size_t written = fwrite(input.data(), 1, input.size(), pipeToChild);
        wroteAll = (written == input.size());
        status = pclose(pipeToChild);
    }

    sigaction(SIGPIPE, &previous, NULL);
    return started;
}

/* ***********************************************************************
 *
 * Name       : cryptsetupWithPassphrase
 *
 * Description: Runs "cryptsetup <subcommand> <args> --key-file=-" and
 *              writes the passphrase to its stdin. Unlike the previous
 *              echo-into-a-shell pattern, the passphrase is never part of
 *              any command line, so it cannot be read from the process
 *              list.
 *
 * Returns    : cryptsetup exit code, or -1 if the command could not be
 *              started or ended abnormally.
 *
 * ************************************************************************/
int cryptsetupWithPassphrase(const string &subcommand, const string &args,
                             const string &passphrase) {
    string cmd = "cryptsetup " + subcommand;
    if (!args.empty())
        cmd += " " + args;
    cmd += " --key-file=-";

    int status;
    bool wroteAll;
    if (!writeToCommand(cmd, passphrase, status, wroteAll)) {
        logMsg(LOG_ERR, "cryptsetup " + subcommand +
               ": could not start the command");
        return -1;
    }
    if (!wroteAll)
        logMsg(LOG_WARNING, "cryptsetup " + subcommand +
               ": could not write the full passphrase to cryptsetup");
    if (status != -1 && WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* ***********************************************************************
 *
 * Name       : generateHwidPassphrase
 *
 * Description: Computes the HWID passphrase for the requested variant.
 *              HWID_SystemUUID = SHA256(system-uuid), the current scheme.
 *              HWID_Firmware = SHA256(system-uuid + baseboard-serial +
 *              chassis-serial), the legacy scheme, used only to open
 *              volumes created by older releases. The byte layout is the
 *              one the existing volumes were created with and must not
 *              change.
 *
 * ************************************************************************/
bool generateHwidPassphrase(PassphraseMechanism variant,
                            string &passphrase) {
    switch (variant) {
        case HWID_SystemUUID: {
            HWIDSystemUUIDGenerator generator;
            return generator.generatePassphrase(passphrase);
        }
        case HWID_Firmware: {
            LegacyHWIDPassphraseGenerator generator;
            return generator.generatePassphrase(passphrase);
        }
        default:
            logMsg(LOG_ERR, "generateHwidPassphrase: not an HWID variant");
            return false;
    }
}

/* ***********************************************************************
 *
 * Name       : readRandomBytes
 *
 * Description: Reads exactly count random bytes from /dev/urandom into
 *              bytes as raw binary. On any failure bytes is left empty.
 *
 * ************************************************************************/
bool readRandomBytes(string &bytes, int count) {
    bytes.clear();
    if (count <= 0 || count > MAX_RANDOM_BYTES)
        return false;

    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        logMsg(LOG_ERR, string("Could not open /dev/urandom: ") +
               strerror(errno));
        return false;
    }

    string buf(static_cast<size_t>(count), '\0');
    size_t total = static_cast<size_t>(count);
    size_t got = 0;
    while (got < total) {
        ssize_t n = read(fd, &buf[got], total - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        got += static_cast<size_t>(n);
    }
    close(fd);

    if (got != total) {
        logMsg(LOG_ERR, "Could not read enough random bytes");
        clearSensitiveString(buf);
        return false;
    }
    bytes.swap(buf);
    return true;
}

/* ***********************************************************************
 *
 * Name       : readOwnerAuthFromFile
 *
 * Description: Reads the shared platform TPM owner auth. Platform
 *              provisioning creates the file; this function only reads
 *              it and never creates, sets or changes it. The content is
 *              returned as raw bytes. The content is never logged.
 *
 *              Returns false when the file is absent, unreadable, empty,
 *              not a regular file or implausibly large. The caller decides
 *              what that means (HWID fallback on a host not yet on TPM,
 *              owner-auth fault on a host with PASSPHRASE_TYPE=TPM).
 *
 * ************************************************************************/
bool readOwnerAuthFromFile(const string &path, string &auth) {
    auth.clear();
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        logMsg(LOG_WARNING, "Owner auth file " + path + " not readable: " +
               strerror(errno));
        return false;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > MAX_OWNER_AUTH_FILE_BYTES) {
        logMsg(LOG_WARNING, "Owner auth file " + path +
               " is not a regular file of plausible size");
        close(fd);
        return false;
    }

    string buf(static_cast<size_t>(st.st_size), '\0');
    size_t total = buf.size();
    size_t got = 0;
    while (got < total) {
        ssize_t n = read(fd, &buf[got], total - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        got += static_cast<size_t>(n);
    }
    close(fd);

    if (got != total) {
        logMsg(LOG_WARNING, "Owner auth file " + path +
               " could not be read completely");
        clearSensitiveString(buf);
        return false;
    }
    auth.swap(buf);
    return true;
}

bool readPlatformOwnerAuth(string &auth) {
    return readOwnerAuthFromFile(TPM_OWNER_AUTH_FILE, auth);
}

// SGX passphrase generator (stub)
class SGXPassphraseGenerator : public PassphraseGenerator {
 public:
    bool generatePassphrase(string &shaPhrase) override {
        // Pretend like shaPhrase is used, to avoid getting the
        // "unused parameter" message from the compiler, which results in
        // compliation errors due to -Werror.
        (void)shaPhrase;
        // Implement SGX-based passphrase generation
        // Replace this with actual generated passphrase
        return "sgx_generated_passphrase";
    }
};

/* ***********************************************************************
 *
 * Name       : ownerAuthArgs
 *
 * Description: tpm2-tools arguments that authorize an NV command with the
 *              owner hierarchy. The owner auth is read by the tool from
 *              the shared platform file, so it never appears on a
 *              command line.
 *
 * ************************************************************************/
string TPMPassphraseGenerator::ownerAuthArgs() const {
    return string("-C o -P file:") + ownerAuthFile_;
}

/* ***********************************************************************
 *
 * Name       : tpmFailureReason
 *
 * Description: One-line reason for a failed tpm2 tool run: the exit
 *              status (or the timeout) and the tool's
 *              "ERROR: Esys_<Function>(0x...) - ..." line, which carries
 *              the TPM2 response code. Only that line is kept, with
 *              non-printable characters replaced, so no other output
 *              reaches the log.
 *
 * ************************************************************************/
static string tpmFailureReason(const string &tool, int status,
                               int timeoutSecs, const string &output) {
    string reason;
    if (status != -1 && WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 124)
            reason = tool + " timed out after " + to_string(timeoutSecs) +
                     " seconds";
        else if (code == 127)
            reason = tool + " is not installed";
        else
            reason = tool + " exit code " + to_string(code);
    } else {
        reason = tool + " ended abnormally";
    }

    // Prefer the tool's own "ERROR: Esys_<Function>(0x...)" line. The
    // TSS library prints "WARNING:esys:..." and "ERROR:esys:..." lines
    // before it; fall back to the first ERROR line if the tool line is
    // missing.
    size_t start = output.find("ERROR: Esys_");
    if (start == string::npos)
        start = output.find("ERROR");
    if (start != string::npos) {
        size_t end = output.find('\n', start);
        string line = output.substr(start, end == string::npos ?
                                    string::npos : end - start);
        if (line.size() > 160)
            line.resize(160);
        for (size_t i = 0; i < line.size(); ++i) {
            unsigned char c = static_cast<unsigned char>(line[i]);
            if (c < 0x20 || c > 0x7e)
                line[i] = '?';
        }
        reason += ": " + line;
    }
    return reason;
}

/* ***********************************************************************
 *
 * Name       : tpmResponseCode
 *
 * Description: The TPM2 response code from the tool's
 *              "ERROR: Esys_<Function>(0x...) - ..." line, for example
 *              0x18B from
 *              "ERROR: Esys_TR_FromTPMPublic(0x18B) - tpm:handle(1):...".
 *
 * Returns    : the response code, or 0 if there is no such line (the tool
 *              timed out, is not installed, or failed before the TPM
 *              answered).
 *
 * ************************************************************************/
static uint32_t tpmResponseCode(const string &output) {
    size_t start = output.find("ERROR: Esys_");
    if (start == string::npos)
        return 0;
    size_t end = output.find('\n', start);
    size_t open = output.find('(', start);
    if (open == string::npos || (end != string::npos && open > end))
        return 0;
    const char *v = output.c_str() + open + 1;
    if (strncmp(v, "0x", 2) != 0 && strncmp(v, "0X", 2) != 0)
        return 0;
    char *endp = NULL;
    errno = 0;
    unsigned long code = strtoul(v, &endp, 16);
    if (errno != 0 || endp == v + 2 || *endp != ')' || code > 0xffffffffUL)
        return 0;
    return static_cast<uint32_t>(code);
}

/* ***********************************************************************
 *
 * Name       : isTpmAuthRejection
 *
 * Description: True if a TPM2 response code is an owner-auth rejection
 *              (a deterministic failure that is not retried): produced by
 *              the TPM itself (TSS layer bits 23:16 zero), format-one (bit
 *              7 set) and error number BAD_AUTH (0x22) or AUTH_FAIL (0x0E).
 *              The parameter bit and the handle/session number are
 *              ignored, so 0x9A2 and 0x98E count; 0 (no code) and codes
 *              from other layers with the same low bits (e.g. 0x7000E) do
 *              not.
 *
 * ************************************************************************/
static bool isTpmAuthRejection(uint32_t rc) {
    if (rc == 0 || (rc & TSS2_RC_LAYER_MASK) != 0 || (rc >> 24) != 0)
        return false;
    if ((rc & TPM_RC_FMT1) == 0)
        return false;
    uint32_t number = rc & TPM_RC_FMT1_ERROR_MASK;
    return number == TPM_RC_BAD_AUTH_NUMBER ||
           number == TPM_RC_AUTH_FAIL_NUMBER;
}

/* ***********************************************************************
 *
 * Name       : parseNvPublic
 *
 * Description: Reads the size and the attribute value from the output of
 *              "tpm2_nvreadpublic <index>", which looks like:
 *                  0x1800001:
 *                    name: 000b...
 *                    ...
 *                    attributes:
 *                      friendly: ownerwrite|ownerread|written
 *                      value: 0x20020002
 *                    size: 32
 *
 * Returns    : true if both values were found.
 *
 * ************************************************************************/
static bool parseNvPublic(const string &output, uint32_t &size,
                          uint32_t &attributes) {
    bool haveSize = false;
    bool haveAttributes = false;
    bool inAttributes = false;
    size_t pos = 0;
    while (pos < output.size()) {
        size_t end = output.find('\n', pos);
        if (end == string::npos)
            end = output.size();
        string line = output.substr(pos, end - pos);
        pos = end + 1;

        size_t first = line.find_first_not_of(" \t");
        if (first == string::npos)
            continue;
        string text = line.substr(first);
        while (!text.empty() &&
               (text.back() == '\r' || text.back() == ' '))
            text.pop_back();

        if (text == "attributes:") {
            inAttributes = true;
        } else if (inAttributes && text.compare(0, 6, "value:") == 0) {
            char *endp = NULL;
            const char *v = text.c_str() + 6;
            errno = 0;
            unsigned long value = strtoul(v, &endp, 0);
            if (errno == 0 && endp != v && value <= 0xffffffffUL) {
                attributes = static_cast<uint32_t>(value);
                haveAttributes = true;
            }
            inAttributes = false;
        } else if (text.compare(0, 5, "size:") == 0) {
            inAttributes = false;
            char *endp = NULL;
            const char *v = text.c_str() + 5;
            errno = 0;
            unsigned long value = strtoul(v, &endp, 10);
            if (errno == 0 && endp != v && value <= 0xffffffffUL) {
                size = static_cast<uint32_t>(value);
                haveSize = true;
            }
        } else if (text.compare(0, 9, "friendly:") != 0) {
            inAttributes = false;
        }
    }
    return haveSize && haveAttributes;
}

/* ***********************************************************************
 *
 * Name       : TPMPassphraseGenerator
 *
 * Description: TPM passphrase generator. The class interface is declared
 *              in PassphraseGenerator.h: TPM detection, the NV index
 *              operations, and the sealing (sealNewPassphrase) and
 *              unsealing (unsealPassphrase) flows. sealPassphrase() is
 *              still a stub that returns false. Nothing in the daemon
 *              calls any of them yet.
 *
 *              Every NV command runs through tpm2-abrmd ("-T tabrmd:") and
 *              is bounded by "timeout <TPM_OP_TIMEOUT_SECS>s".
 *
 * ************************************************************************/
TPMPassphraseGenerator::TPMPassphraseGenerator()
    : ownerAuthFile_(TPM_OWNER_AUTH_FILE) {}

bool TPMPassphraseGenerator::generatePassphrase(string &shaPhrase) {
    // Without the caller's knowledge of the vault, assume one may exist,
    // so an index of ours is never removed.
    return sealNewPassphrase(shaPhrase, true);
}

/* ***********************************************************************
 *
 * Name       : ownerAuthReadable
 *
 * Description: The owner-auth file is present and readable; the TPM is
 *              not used without it.
 *              The tools read it themselves through "-P file:"; the
 *              content read here is only checked and then cleared.
 *
 * ************************************************************************/
bool TPMPassphraseGenerator::ownerAuthReadable() {
    string auth;
    bool ok = readOwnerAuthFromFile(ownerAuthFile_, auth);
    ::clearSensitiveString(auth);
    return ok;
}

/* ***********************************************************************
 *
 * Name       : sealNewPassphrase
 *
 * Description: Sealing flow: check the NV index once, define
 *              it, and write 32 new random bytes to it.
 *              - Absent: define it.
 *              - Ours and no vault exists: a stale index from before a
 *                reinstall; remove it and define it again.
 *              - Ours and a vault may exist: leave it, it may hold the
 *                passphrase of that vault.
 *              - Foreign: conflict, left untouched.
 *              - Unknown: not retried and not touched.
 *              A define that fails with TPM_RC_NV_DEFINED re-checks the
 *              index once and is handled as above; it is not retried
 *              blindly. An index defined here is removed again if the
 *              write fails. Failures are logged at LOG_ERR with the
 *              TPM2 response code, and false is returned; the caller is
 *              to use the HWID_V2 passphrase instead.
 *
 * ************************************************************************/
bool TPMPassphraseGenerator::sealNewPassphrase(string &passphrase,
                                               bool vaultExists) {
    ::clearSensitiveString(passphrase);
    const string idx = string("TPM NV index ") + TPM_NV_INDEX_STR;

    if (!ownerAuthReadable()) {
        logMsg(LOG_ERR, "Not sealing a TPM passphrase: the owner-auth file " +
               ownerAuthFile_ + " is absent or unreadable");
        return false;
    }

    // Up to two passes: the second only after a define that found the
    // index already defined.
    for (int pass = 0; pass < 2; ++pass) {
        NvIndexState state = checkNVIndex();
        if (state == NvIndexState::Unknown) {
            logMsg(LOG_ERR, "Not sealing a TPM passphrase: the state of " +
                   idx + " is unknown; it is left untouched");
            return false;
        }
        if (state == NvIndexState::Foreign) {
            logMsg(LOG_ERR, "Not sealing a TPM passphrase: " + idx +
                   " is in use by something else");
            return false;
        }
        if (state == NvIndexState::Ours) {
            if (vaultExists) {
                logMsg(LOG_ERR, "Not sealing a TPM passphrase: " + idx +
                       " is already defined and a vault may need it; it is"
                       " left untouched");
                return false;
            }
            logMsg(LOG_INFO, idx + " is left from a previous install;"
                   " removing it");
            if (!removeNVIndex()) {
                logMsg(LOG_ERR, "Not sealing a TPM passphrase: could not"
                       " remove the stale " + idx + ": " + lastTpmError_);
                return false;
            }
        }

        if (defineNVIndex())
            break;
        string reason = lastTpmError_;
        if (lastTpmRc_ == TPM_RC_NV_DEFINED && pass == 0) {
            logMsg(LOG_WARNING, idx + " was defined since it was checked;"
                   " checking it again");
            continue;
        }
        logMsg(LOG_ERR, "Not sealing a TPM passphrase: could not define " +
               idx + ": " + reason);
        return false;
    }

    string bytes;
    if (!generateRandomBytes(bytes, TPM_PASSPHRASE_SIZE)) {
        logMsg(LOG_ERR, "Not sealing a TPM passphrase: could not read " +
               to_string(TPM_PASSPHRASE_SIZE) + " random bytes");
        if (!removeNVIndex())
            logMsg(LOG_ERR, "Could not remove " + idx + " after the failure: " +
                   lastTpmError_);
        return false;
    }
    if (!writeNVIndex(bytes)) {
        string reason = lastTpmError_;
        ::clearSensitiveString(bytes);
        logMsg(LOG_ERR, "Not sealing a TPM passphrase: could not write " +
               idx + ": " + reason);
        if (!removeNVIndex())
            logMsg(LOG_ERR, "Could not remove " + idx + " after the failure: " +
                   lastTpmError_);
        return false;
    }
    passphrase.swap(bytes);
    logMsg(LOG_INFO, "Sealed a new passphrase in " + idx);
    return true;
}

bool TPMPassphraseGenerator::detectTPM() {
    // true only if tpm2_getcap reaches the resource manager (exit 0) within
    // the timeout; "timeout" ends the command with exit 124 otherwise.
    string cmd = string("timeout ") + to_string(TPM_DETECT_TIMEOUT_SECS) +
                 "s tpm2_getcap properties-fixed -T " + TPM_TCTI + " 2>&1";
    FILE *out = popen(cmd.c_str(), "r");
    if (!out) {
        logMsg(LOG_WARNING, "TPM not detected: could not run tpm2_getcap");
        return false;
    }

    // Drain the output (properties-fixed prints a few KB) but keep only the
    // start of it for the failure reason.
    string firstLines;
    char buf[256];
    while (fgets(buf, sizeof(buf), out) != NULL) {
        if (firstLines.size() < 200)
            firstLines.append(buf);
    }
    int status = pclose(out);

    if (status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        logMsg(LOG_INFO, "TPM detected: the TPM resource manager responded");
        return true;
    }

    string reason;
    if (status != -1 && WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 124)
            reason = "timed out after " +
                     to_string(TPM_DETECT_TIMEOUT_SECS) + " seconds";
        else if (code == 127)
            reason = "tpm2_getcap is not installed";
        else
            reason = "tpm2_getcap exit code " + to_string(code);
    } else {
        reason = "tpm2_getcap ended abnormally";
    }
    // Keep the log to one line.
    for (size_t i = 0; i < firstLines.size(); ++i)
        if (firstLines[i] == '\n' || firstLines[i] == '\r')
            firstLines[i] = ' ';
    if (!firstLines.empty())
        reason += ": " + firstLines.substr(0, 160);
    logMsg(LOG_WARNING, "TPM not detected: " + reason);
    return false;
}

/* ***********************************************************************
 *
 * Name       : unsealPassphrase
 *
 * Description: Unsealing flow: read the passphrase from the NV
 *              index with the owner auth, up to TPM_MAX_RETRIES attempts
 *              TPM_RETRY_DELAY_SECS apart. An owner-auth rejection is
 *              deterministic and is not retried; a failure without a
 *              parseable response code is a generic failure and is
 *              retried. A missing owner-auth
 *              file means no NV read at all. After the last attempt the
 *              failure is logged at LOG_CRIT. This function never calls
 *              recoverVault(): without a passphrase there is nothing to
 *              open the vault with. The outcome is in
 *              lastUnsealResult().
 *
 * ************************************************************************/
bool TPMPassphraseGenerator::unsealPassphrase(string &passphrase) {
    ::clearSensitiveString(passphrase);
    const string idx = string("TPM NV index ") + TPM_NV_INDEX_STR;

    if (!ownerAuthReadable()) {
        lastUnsealResult_ = UnsealResult::OwnerAuthMissing;
        logMsg(LOG_ERR, "Cannot unseal the TPM passphrase: the owner-auth"
               " file " + ownerAuthFile_ + " is absent or unreadable; " +
               idx + " was not read");
        return false;
    }

    for (int attempt = 1; attempt <= TPM_MAX_RETRIES; ++attempt) {
        if (readNVIndex(passphrase)) {
            lastUnsealResult_ = UnsealResult::Unsealed;
            if (attempt > 1)
                logMsg(LOG_INFO, "Unsealed the TPM passphrase on attempt " +
                       to_string(attempt));
            return true;
        }
        if (isTpmAuthRejection(lastTpmRc_)) {
            lastUnsealResult_ = UnsealResult::OwnerAuthRejected;
            logMsg(LOG_ERR, "Cannot unseal the TPM passphrase: the TPM"
                   " rejected the owner auth (not retried): " +
                   lastTpmError_);
            return false;
        }
        if (attempt < TPM_MAX_RETRIES) {
            logMsg(LOG_WARNING, "Unsealing the TPM passphrase failed on"
                   " attempt " + to_string(attempt) + " of " +
                   to_string(TPM_MAX_RETRIES) + ": " + lastTpmError_ +
                   "; retrying in " + to_string(TPM_RETRY_DELAY_SECS) +
                   " seconds");
            sleep(TPM_RETRY_DELAY_SECS);
        }
    }
    lastUnsealResult_ = UnsealResult::TpmFailure;
    logMsg(LOG_CRIT, "Cannot unseal the TPM passphrase from " + idx +
           " after " + to_string(TPM_MAX_RETRIES) + " attempts: " +
           lastTpmError_);
    return false;
}

bool TPMPassphraseGenerator::sealPassphrase(const string &passphrase) {
    (void)passphrase;
    return false;
}

bool TPMPassphraseGenerator::removeNVIndex() {
    string cmd = string("tpm2_nvundefine ") + TPM_NV_INDEX_STR + " " +
                 ownerAuthArgs() + " -T " + TPM_TCTI;
    string output;
    if (!runTpmCmd(cmd, output, TPM_OP_TIMEOUT_SECS)) {
        logMsg(LOG_WARNING, string("Could not remove TPM NV index ") +
               TPM_NV_INDEX_STR + ": " + lastTpmError_);
        return false;
    }
    logMsg(LOG_INFO, string("Removed TPM NV index ") + TPM_NV_INDEX_STR);
    return true;
}

NvIndexState TPMPassphraseGenerator::checkNVIndex() {
    // Reading the public area needs no authorization.
    string cmd = string("tpm2_nvreadpublic ") + TPM_NV_INDEX_STR + " -T " +
                 TPM_TCTI;
    string output;
    if (!runTpmCmd(cmd, output, TPM_OP_TIMEOUT_SECS)) {
        // Only the TPM saying "no such handle" means the index is absent.
        // A timeout, a missing tool or resource manager, or any other
        // response code leaves the state unknown, so callers do not
        // define or remove the index after a transient failure.
        if (lastTpmRc_ == TPM_RC_HANDLE_1) {
            logMsg(LOG_INFO, string("TPM NV index ") + TPM_NV_INDEX_STR +
                   " is not defined");
            return NvIndexState::Absent;
        }
        logMsg(LOG_WARNING, string("Could not read the public area of TPM "
               "NV index ") + TPM_NV_INDEX_STR + ": " + lastTpmError_);
        return NvIndexState::Unknown;
    }

    uint32_t size = 0;
    uint32_t attributes = 0;
    if (!parseNvPublic(output, size, attributes)) {
        logMsg(LOG_ERR, string("TPM NV index ") + TPM_NV_INDEX_STR +
               " exists but its size and attributes could not be read");
        return NvIndexState::Unknown;
    }

    char attrHex[16];
    snprintf(attrHex, sizeof(attrHex), "0x%08x", attributes);
    if (size != static_cast<uint32_t>(TPM_NV_SIZE) ||
        (attributes & ~TPM_NV_ATTR_WRITTEN) != TPM_NV_ATTRIBUTES) {
        logMsg(LOG_ERR, string("TPM NV index ") + TPM_NV_INDEX_STR +
               " is in use by something else (size " + to_string(size) +
               ", attributes " + attrHex + "); it is left untouched");
        return NvIndexState::Foreign;
    }
    return NvIndexState::Ours;
}

/* ***********************************************************************
 *
 * Name       : readStderrFile
 *
 * Description: Reads up to TPM_STDERR_MAX_BYTES of a tool's stderr from
 *              the temporary file it was redirected to, then removes the
 *              file. stderr never carries the passphrase.
 *
 * ************************************************************************/
static const size_t TPM_STDERR_MAX_BYTES = 4096;

static string readStderrFile(const string &path) {
    string text;
    FILE *f = fopen(path.c_str(), "r");
    if (f) {
        char buf[512];
        size_t n;
        while (text.size() < TPM_STDERR_MAX_BYTES &&
               (n = fread(buf, 1, sizeof(buf), f)) > 0)
            text.append(buf, n);
        fclose(f);
    }
    unlink(path.c_str());
    if (text.size() > TPM_STDERR_MAX_BYTES)
        text.resize(TPM_STDERR_MAX_BYTES);
    return text;
}

bool TPMPassphraseGenerator::runTpmCmd(const string &cmd, string &result,
                                       int timeoutSecs, bool stderrApart) {
    // By default stdout and stderr are captured together: on failure the
    // tool prints its "ERROR: Esys_<Function>(0x...)" line, which callers
    // log. With stderrApart, stderr goes to a private temporary file
    // instead, so a warning printed on a successful run cannot be mixed
    // into the data on stdout; the file is read only if the run fails.
    // If the file cannot be created, stderr is discarded: a successful
    // run still works, and a failure is reported without its error line.
    result.clear();
    lastTpmError_.clear();
    lastTpmRc_ = 0;
    string tool = cmd.substr(0, cmd.find(' '));
    string errPath;
    string redirect = " 2>&1";
    if (stderrApart) {
        char tmpl[] = "/tmp/luks-fs-mgr-tpm.XXXXXX";
        int fd = mkstemp(tmpl);           // mode 0600, owned by the daemon
        if (fd >= 0) {
            close(fd);
            errPath = tmpl;
            redirect = " 2>'" + errPath + "'";
        } else {
            logMsg(LOG_WARNING, "Could not create a temporary file for the "
                   "stderr of " + tool + "; it is discarded");
            redirect = " 2>/dev/null";
        }
    }
    string full = "timeout " + to_string(timeoutSecs) + "s " + cmd + redirect;

    FILE *out = popen(full.c_str(), "r");
    if (!out) {
        if (!errPath.empty())
            unlink(errPath.c_str());
        lastTpmError_ = "could not run " + tool;
        return false;
    }
    char buf[256];
    size_t n;
    // Reserve once so append() does not reallocate and leave copies of
    // NV data in freed memory; the tools used here print far less.
    result.reserve(4096);
    while ((n = fread(buf, 1, sizeof(buf), out)) > 0)
        result.append(buf, n);
    int status = pclose(out);
    // buf may hold NV data read by tpm2_nvread.
    volatile char *vbuf = buf;
    for (size_t i = 0; i < sizeof(buf); ++i)
        vbuf[i] = 0;

    if (status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        if (!errPath.empty())
            unlink(errPath.c_str());
        return true;
    }

    // The output of a failed command is not passed on. Its error text is
    // in the combined output, or in the stderr file when kept apart.
    string errText = stderrApart
        ? (errPath.empty() ? string() : readStderrFile(errPath))
        : result;
    ::clearSensitiveString(result);
    lastTpmError_ = tpmFailureReason(tool, status, timeoutSecs, errText);
    if (status != -1 && WIFEXITED(status) && WEXITSTATUS(status) != 124 &&
        WEXITSTATUS(status) != 127)
        lastTpmRc_ = tpmResponseCode(errText);
    ::clearSensitiveString(errText);
    return false;
}

bool TPMPassphraseGenerator::generateRandomBytes(string &bytes, int count) {
    return readRandomBytes(bytes, count);
}

bool TPMPassphraseGenerator::defineNVIndex() {
    string cmd = string("tpm2_nvdefine ") + TPM_NV_INDEX_STR + " " +
                 ownerAuthArgs() + " -s " + to_string(TPM_NV_SIZE) +
                 " -a \"" + TPM_NV_ATTRIBUTES_STR + "\" -T " + TPM_TCTI;
    string output;
    if (!runTpmCmd(cmd, output, TPM_OP_TIMEOUT_SECS)) {
        logMsg(LOG_WARNING, string("Could not define TPM NV index ") +
               TPM_NV_INDEX_STR + ": " + lastTpmError_);
        return false;
    }
    logMsg(LOG_INFO, string("Defined TPM NV index ") + TPM_NV_INDEX_STR);
    return true;
}

bool TPMPassphraseGenerator::writeNVIndex(const string &data) {
    lastTpmError_.clear();
    lastTpmRc_ = 0;
    if (data.size() != static_cast<size_t>(TPM_NV_SIZE)) {
        lastTpmError_ = "data is " + to_string(data.size()) +
                        " bytes, expected " + to_string(TPM_NV_SIZE);
        logMsg(LOG_ERR, string("Not writing TPM NV index ") +
               TPM_NV_INDEX_STR + ": " + lastTpmError_);
        return false;
    }

    // The data goes to tpm2_nvwrite through stdin ("-i -"), never on a
    // command line. The tool's output is discarded, so its error line is
    // not available here, only the exit status: lastTpmRc_ stays 0 and
    // an owner-auth rejection on the write is reported as a generic
    // failure. That is enough because the caller handles every write
    // failure the same way (the seal fails and the index defined for it
    // is removed); only the unseal path needs to tell a rejection apart.
    string cmd = "timeout " + to_string(TPM_OP_TIMEOUT_SECS) +
                 "s tpm2_nvwrite " + TPM_NV_INDEX_STR + " " +
                 ownerAuthArgs() + " -i - -T " + TPM_TCTI +
                 " >/dev/null 2>&1";

    int status;
    bool wroteAll;
    bool ok = false;
    if (!writeToCommand(cmd, data, status, wroteAll))
        lastTpmError_ = "could not run tpm2_nvwrite";
    else if (!wroteAll)
        lastTpmError_ = "could not pass the data to tpm2_nvwrite";
    else if (status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0)
        ok = true;
    else
        lastTpmError_ = tpmFailureReason("tpm2_nvwrite", status,
                                         TPM_OP_TIMEOUT_SECS, "");

    if (!ok)
        logMsg(LOG_WARNING, string("Could not write TPM NV index ") +
               TPM_NV_INDEX_STR + ": " + lastTpmError_);
    return ok;
}

bool TPMPassphraseGenerator::readNVIndex(string &data) {
    ::clearSensitiveString(data);
    string cmd = string("tpm2_nvread ") + TPM_NV_INDEX_STR + " " +
                 ownerAuthArgs() + " -s " + to_string(TPM_NV_SIZE) +
                 " -T " + TPM_TCTI;
    string output;
    // stderr apart: a warning from the tools on a successful read must
    // not be mixed into the passphrase on stdout.
    if (!runTpmCmd(cmd, output, TPM_OP_TIMEOUT_SECS, true)) {
        logMsg(LOG_WARNING, string("Could not read TPM NV index ") +
               TPM_NV_INDEX_STR + ": " + lastTpmError_);
        return false;
    }
    // Exactly the NV size, raw bytes. Anything else is a failure; the
    // bytes are not logged.
    if (output.size() != static_cast<size_t>(TPM_NV_SIZE)) {
        lastTpmError_ = "tpm2_nvread returned " + to_string(output.size()) +
                        " bytes, expected " + to_string(TPM_NV_SIZE);
        ::clearSensitiveString(output);
        logMsg(LOG_WARNING, string("Could not read TPM NV index ") +
               TPM_NV_INDEX_STR + ": " + lastTpmError_);
        return false;
    }
    data.swap(output);
    return true;
}

void TPMPassphraseGenerator::clearSensitiveString(string &s) {
    ::clearSensitiveString(s);
}


unique_ptr<PassphraseGenerator> PassphraseGeneratorFactory
    ::createPassphraseGenerator(PassphraseMechanism mechanism) {
        switch (mechanism) {
            case HWID_Firmware:
                return std::unique_ptr<LegacyHWIDPassphraseGenerator>(new
                                       LegacyHWIDPassphraseGenerator());
            case HWID_SystemUUID:
                return std::unique_ptr<HWIDSystemUUIDGenerator>(new
                                       HWIDSystemUUIDGenerator());
            case SGX_EncryptedFile:
                return std::unique_ptr<SGXPassphraseGenerator>(new
                                       SGXPassphraseGenerator());
            case TPM_EncryptedFile:
                return std::unique_ptr<TPMPassphraseGenerator>(new
                                       TPMPassphraseGenerator());
            default:
                return std::unique_ptr<HWIDSystemUUIDGenerator>(new
                                       HWIDSystemUUIDGenerator());
        }
}

