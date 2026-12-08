/*
 * NexIOS RTOS — userspace burn-in workload
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * burnin — unbounded prime workload for 24 h burn-in runs.
 *
 * Intended invocation (see scripts/burnin.sh for the host driver):
 *   loadelf burnin.c.elf
 *   runelf
 *
 * Never returns: each round re-runs the trial-division prime search, then
 * emits one heartbeat line with the round number, the last prime found,
 * cumulative executed CPU time and the number of GETRANDOM calls served.
 * A .bss canary block is verified every round so a silent memory
 * corruption surfaces as a "BURNIN CANARY MISMATCH" line instead of
 * hiding; each round also draws 32 bytes from GETRANDOM to keep the
 * syscall + entropy path exercised.
 *
 * Safety notes (see userspace/user-app.c):
 *   - All syscall out-params live in file-scope statics (.bss, fully
 *     mapped and zero-filled by the loader) — never pass stack-local
 *     buffers to syscalls (the initial user stack is only partially
 *     mapped and the kernel copy path would fault).
 *   - All output goes through unbuffered write() (never stdio).
 *   - No sys_yield() in the compute loop: the run must measure natural
 *     preemption; the heartbeat write is the syscall boundary.
 */

#include <syscall.h>
#include <unistd.h>
#include <stddef.h>

/* Must match kernel struct TaskTimes (src/kernel/task/task.hpp) exactly:
 * four consecutive uint64_t fields. */
struct burnin_task_times {
    unsigned long exec_ns_total;
    unsigned long exec_period_ns;
    unsigned long executed_ticks;
    unsigned long wcet_ticks;
};

/* Primes per round: keeps one heartbeat roughly every second on TCG and
 * every few milliseconds on hardware, so a 24 h log stays readable. */
#define BURNIN_ROUND_PRIMES 20000UL
#define BURNIN_CANARY_WORDS 256UL
#define BURNIN_CANARY_MAGIC 0xB012CAFEF00D1234UL
#define BURNIN_RAND_BYTES 32UL

static struct burnin_task_times g_cpu;
static char g_out[96];
static unsigned long g_canary[BURNIN_CANARY_WORDS];
static unsigned char g_rand[BURNIN_RAND_BYTES];

static void emit_str(const char *s) {
    size_t len = 0;

    while (s[len])
        ++len;
    write(STDOUT_FILENO, s, len);
}

/* Unbuffered decimal emitter: "<prefix><num><suffix>\n" via one write(). */
static void emit_num_line(const char *prefix, unsigned long num,
                          const char *suffix) {
    size_t pos = 0;
    char rev[24];
    int r = 0;

    while (prefix[pos] && pos < sizeof(g_out) - 32) {
        g_out[pos] = prefix[pos];
        ++pos;
    }
    if (num == 0) {
        rev[r++] = '0';
    } else {
        while (num > 0 && r < 23) {
            rev[r++] = (char)('0' + (num % 10));
            num /= 10;
        }
    }
    while (r > 0 && pos < sizeof(g_out) - 2)
        g_out[pos++] = rev[--r];
    while (*suffix && pos < sizeof(g_out) - 2) {
        g_out[pos++] = *suffix++;
    }
    g_out[pos++] = '\n';
    write(STDOUT_FILENO, g_out, pos);
}

/*
 * Trial-division primality test.  Overflow-safe bound: d <= n / d
 * (d * d <= n overflows at 64-bit for d > 2^32).
 */
static int is_prime(unsigned long n) {
    unsigned long d;

    if (n < 2)
        return 0;
    if (n % 2 == 0)
        return n == 2;
    for (d = 3; d <= n / d; d += 2) {
        if (n % d == 0)
            return 0;
    }
    return 1;
}

static void canary_init(void) {
    unsigned long i;

    for (i = 0; i < BURNIN_CANARY_WORDS; ++i)
        g_canary[i] = BURNIN_CANARY_MAGIC ^ (i * 0x9E3779B97F4A7C15UL);
}

/* @return 1 when intact, 0 on the first corrupted word. */
static int canary_verify(void) {
    unsigned long i;

    for (i = 0; i < BURNIN_CANARY_WORDS; ++i) {
        if (g_canary[i] != (BURNIN_CANARY_MAGIC ^ (i * 0x9E3779B97F4A7C15UL)))
            return 0;
    }
    return 1;
}

int main(void) {
    unsigned long round = 0;
    unsigned long rand_ok = 0;

    canary_init();
    emit_str("burnin: unbounded prime workload started\n");

    for (;;) {
        unsigned long found = 0;
        unsigned long n = 2;
        unsigned long last = 0;
        long times_ok;

        while (found < BURNIN_ROUND_PRIMES) {
            if (is_prime(n)) {
                ++found;
                last = n;
            }
            ++n;
        }
        ++round;

        if (!canary_verify()) {
            emit_str("BURNIN CANARY MISMATCH after round ");
            emit_num_line("", round, "");
        }

        if (__syscall5(SYS_GETRANDOM, (long)g_rand, (long)BURNIN_RAND_BYTES,
                       0, 0) == (long)BURNIN_RAND_BYTES)
            ++rand_ok;

        times_ok = __syscall5(SYS_TIMES, 0, (long)&g_cpu, 0, 0);

        emit_num_line("burnin round ", round, "");
        emit_num_line("  last prime: ", last, "");
        if (times_ok == 0)
            emit_num_line("  exec ms: ", g_cpu.exec_ns_total / 1000000UL, "");
        emit_num_line("  getrandom ok: ", rand_ok, "");
    }
}
