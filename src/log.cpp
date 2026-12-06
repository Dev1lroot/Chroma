// SPDX-License-Identifier: AGPL-3.0-or-later
#include "log.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <QSysInfo>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>

#if defined(__linux__) || defined(__APPLE__)
#include <execinfo.h>
#include <fcntl.h>
#include <unistd.h>
#define LOG_POSIX 1
#endif

namespace Log {

namespace {

const char* kCleanEnd = "--- exit (clean) ---";
const char* kEndMark = "--- exit";   // (clean, or told to stop: not a crash)
QString g_file, g_folder, g_crashed;
int g_fd = -1;   // the log, written straight to the file: usable from the crash handler too
std::mutex g_mutex;

void writeRaw(const char* s, size_t n) {
#ifdef LOG_POSIX
    if (g_fd >= 0) {
        while (n > 0) {
            const ssize_t w = ::write(g_fd, s, n);
            if (w <= 0) break;
            s += w, n -= size_t(w);
        }
    }
#else
    (void)s, (void)n;
#endif
}

void writeLine(const QByteArray& line) {
    std::lock_guard<std::mutex> lock(g_mutex);
    writeRaw(line.constData(), size_t(line.size()));
#ifndef LOG_POSIX
    if (!g_file.isEmpty()) {
        QFile f(g_file);
        if (f.open(QIODevice::Append)) f.write(line);
    }
#endif
    std::fwrite(line.constData(), 1, size_t(line.size()), stderr);
}

void messageHandler(QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
    const char* level = type == QtDebugMsg ? "debug" : type == QtInfoMsg ? "info" : type == QtWarningMsg ? "WARNING"
                      : type == QtCriticalMsg ? "ERROR" : "FATAL";
    QByteArray line = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz")).toUtf8() + ' ' + level + "  " + msg.toUtf8();
    if (type >= QtWarningMsg && ctx.file) line += QByteArray("  (") + ctx.file + ':' + QByteArray::number(ctx.line) + ')';
    writeLine(line + '\n');
    if (type == QtFatalMsg) std::abort();   // (the crash handler writes the backtrace)
}

#ifdef LOG_POSIX
void stopHandler(int sig) {   // told to stop (logout, kill, Ctrl+C): not a crash
    const char* m = sig == SIGTERM ? "--- exit (SIGTERM: told to stop) ---\n" : sig == SIGHUP ? "--- exit (SIGHUP: session closed) ---\n"
                                                                              : "--- exit (SIGINT: interrupted) ---\n";
    writeRaw(m, std::strlen(m));
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

void crashHandler(int sig) {
    // only what is safe in a signal handler: write(2) and backtrace_symbols_fd
    const char* name = sig == SIGSEGV ? "SIGSEGV (bad memory access)" : sig == SIGABRT ? "SIGABRT (aborted)"
                     : sig == SIGFPE ? "SIGFPE (arithmetic error)" : sig == SIGILL ? "SIGILL (illegal instruction)"
                     : sig == SIGBUS ? "SIGBUS (bus error)" : "a fatal signal";
    const char* head = "\n*** CRASHED: ";
    writeRaw(head, std::strlen(head));
    writeRaw(name, std::strlen(name));
    const char* bt = " ***\nbacktrace (newest first; addr2line -e <binary> -f -C <offset> names a line):\n";
    writeRaw(bt, std::strlen(bt));
    void* frames[64];
    const int n = backtrace(frames, 64);
    if (g_fd >= 0) backtrace_symbols_fd(frames, n, g_fd);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    std::signal(sig, SIG_DFL);   // and die as it would have (a core dump, the exit status)
    std::raise(sig);
}
#endif

void installCrashHandlers() {
#ifdef LOG_POSIX
    static char altStack[1 << 16];   // (a stack overflow leaves no stack to run the handler on)
    stack_t ss{};
    ss.ss_sp = altStack;
    ss.ss_size = sizeof altStack;
    sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_handler = crashHandler;
    sa.sa_flags = SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGABRT, SIGFPE, SIGILL, SIGBUS}) sigaction(sig, &sa, nullptr);
    struct sigaction stop{};
    stop.sa_handler = stopHandler;
    sigemptyset(&stop.sa_mask);
    for (int sig : {SIGTERM, SIGINT, SIGHUP}) sigaction(sig, &stop, nullptr);
    void* warm[1];
    backtrace(warm, 1);   // (loads what backtrace needs now, not while crashing)
#endif
    std::set_terminate([] {
        QByteArray what = "an unknown exception";
        if (std::exception_ptr e = std::current_exception()) {
            try {
                std::rethrow_exception(e);
            } catch (const std::exception& x) {
                what = QByteArray("std::exception: ") + x.what();
            } catch (...) {
            }
        }
        writeLine("*** uncaught " + what + " ***\n");
        std::abort();
    });
}

} // namespace

void start() {
    g_folder = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/logs");
    QDir dir(g_folder);
    dir.mkpath(QStringLiteral("."));
    const QString app = QCoreApplication::applicationName().toLower();
    // the run before: did it end cleanly?
    QStringList logs = dir.entryList({app + QStringLiteral("-*.log")}, QDir::Files, QDir::Name);
    if (!logs.isEmpty()) {
        QFile last(dir.filePath(logs.last()));
        if (last.open(QIODevice::ReadOnly)) {
            if (last.size() > 4096) last.seek(last.size() - 4096);
            if (!last.readAll().contains(kEndMark)) g_crashed = last.fileName();
        }
    }
    while (logs.size() >= 10) dir.remove(logs.takeFirst());   // (the last ten kept)
    g_file = dir.filePath(app + QDateTime::currentDateTime().toString(QStringLiteral("-yyyyMMdd-HHmmss")) + QStringLiteral(".log"));
#ifdef LOG_POSIX
    g_fd = ::open(QFile::encodeName(g_file).constData(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
#endif
    qInstallMessageHandler(messageHandler);
    installCrashHandlers();
    writeLine(QStringLiteral("%1 %2, Qt %3, %4 (%5), started %6\nlog: %7\n")
                  .arg(QCoreApplication::applicationName(), QCoreApplication::applicationVersion(), QString::fromLatin1(qVersion()),
                       QSysInfo::prettyProductName(), QSysInfo::currentCpuArchitecture(),
                       QDateTime::currentDateTime().toString(Qt::ISODate), g_file)
                  .toUtf8());
    if (!g_crashed.isEmpty()) writeLine(("the run before did not end cleanly: " + g_crashed + '\n').toUtf8());
}

void finish() { writeLine(QByteArray(kCleanEnd) + '\n'); }

QString file() { return g_file; }
QString folder() { return g_folder; }
QString crashedRun() { return g_crashed; }

} // namespace Log
