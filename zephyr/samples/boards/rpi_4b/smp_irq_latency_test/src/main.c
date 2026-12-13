/*
 * Zephyr IRQ (Interrupt Request) entry latency performance test using physical
 * timer interrupts.
 *
 * Intended hardware: Raspberry Pi 4B (4-core ARM Cortex-A72)
 *
 * Measurement details:
 *   - Timing source: ARM Counter-timer Physical Count Register (CNTPCT_EL0),
 *     read directly as a 64-bit counter.
 *   - Interrupt firing: per-core non-secure physical timer comparator
 *     (CNTP_CVAL_EL0), which fires the local non-secure physical-timer PPI 
 *     Private Peripheral Interrupt) when the condition is met.
 *   - Zephyr's system timer uses the virtual-timer PPI on the standard
 *     arm_arch_timer path. This test therefore uses the separate non-secure
 *     physical-timer PPI and does not reprogram Zephyr's kernel timer.
 *   - Simulate 5 different load levels from 0% to 90%, each level collecting
 *     SAMPLE_COUNT number of samples.
 */

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

// Required before arch_interface.h to avoid implicit declarations.
#include <zephyr/irq.h>
#include <zephyr/arch/arch_interface.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/timer/arm_arch_timer.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/cpu_load.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/time_units.h>
#include <zephyr/sys/util.h>

// Build assumptions: ARM64, SMP, thread pinning, and CPU load stats.
#if !defined(CONFIG_ARM64)
#error "This test requires Zephyr ARM64 (AArch64)."
#endif

#if !defined(CONFIG_SMP) || !CONFIG_SMP
#error "Build with CONFIG_SMP=y."
#endif

#if !defined(CONFIG_SCHED_CPU_MASK) || !CONFIG_SCHED_CPU_MASK
#error "Build with CONFIG_SCHED_CPU_MASK=y for pinned threads."
#endif

#if !defined(CONFIG_CPU_LOAD_BACKEND_RUNTIME_STATS) || \
    !CONFIG_CPU_LOAD_BACKEND_RUNTIME_STATS
#error "Use CONFIG_CPU_LOAD_BACKEND_RUNTIME_STATS=y for multi-core CPU load."
#endif

#define CORE_COUNT              4U

// Sample size and warm up size.
#define SAMPLE_COUNT            50000U
#define WARMUP_COUNT            100U
#define TOTAL_IRQ_COUNT         (SAMPLE_COUNT + WARMUP_COUNT)

// 1000 IRQ per second.
#define IRQ_PERIOD_US           1000U
// 1ms initial delay for the first deadline per test.
#define IRQ_FIRST_DELAY_US      1000U

// Each time slice of simulated load.
#define LOAD_PERIOD_MS          20U
#define LOAD_SETTLE_PERIODS     2U

// Timeout of each test.
#define MEASUREMENT_TIMEOUT_S   60U

// Thread stack size for static allocation.
#define THREAD_STACK_SIZE       4096U

// Define priorities, simulated load has lower priority than the tester.
#define TEST_THREAD_PRIORITY    K_PRIO_PREEMPT(1)
#define LOAD_THREAD_PRIORITY    K_PRIO_PREEMPT(2)

// Load levels.
static const uint8_t load_levels[] = { 0U, 25U, 50U, 75U, 90U };
#define LOAD_LEVEL_COUNT ARRAY_SIZE(load_levels)

// Make sure number of cores is as expected.
BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS == CORE_COUNT,
             "Set CONFIG_MP_MAX_NUM_CPUS=4 for this test.");
// Make sure the non-secure timer is not used by Zephyr.
BUILD_ASSERT(ARM_TIMER_NON_SECURE_IRQ != ARM_TIMER_VIRTUAL_IRQ,
    "The test physical timer PPI must differ from Zephyr's virtual timer PPI.");

// Final stats per test per core.
struct irq_stats {
	uint64_t min_ticks;
	uint64_t max_ticks;
	uint64_t average_ticks;
	uint64_t median_ticks;
	uint64_t stddev_milliticks;
    uint64_t p95_ticks;
    uint64_t p997_ticks;
    uint32_t missed_periods;
	int actual_load_permille;
	int status;
};

// Runtime context per core.
struct core_context {
	volatile uint64_t next_deadline;
	volatile uint32_t irq_count;
	volatile bool armed;
    volatile uint32_t missed_periods;
	// Store all IRQ latency samples.
	uint64_t samples[SAMPLE_COUNT];
	atomic_t requested_load_percent;
    // Atomic flag to signal stop.
	atomic_t stop_load_thread;
	struct k_sem irq_done;
	struct irq_stats results[LOAD_LEVEL_COUNT];
};
static struct core_context cores[CORE_COUNT];

// Static thread structures.
static struct k_thread bench_threads[CORE_COUNT];
static struct k_thread load_threads[CORE_COUNT];

K_THREAD_STACK_ARRAY_DEFINE(bench_stacks, CORE_COUNT, THREAD_STACK_SIZE);
K_THREAD_STACK_ARRAY_DEFINE(load_stacks, CORE_COUNT, THREAD_STACK_SIZE);

// Synchronize workers.
static struct k_sem workers_done;

// Used for phase synchronization.
static struct k_mutex phase_mutex;
static struct k_condvar phase_cond;
static unsigned int phase_arrived;
static unsigned int phase_count;

// Clock frequency.
static uint64_t counter_frequency_hz;
// Tick per IRQ firing period.
static uint64_t irq_period_ticks;
static uint64_t first_delay_ticks;
// Tick per worker load period.
static uint64_t load_period_ticks;

/*
 * Return the reading of the CNTPCT_EL0 register.
 * Forced inline to not add function overhead.
 */
static ALWAYS_INLINE uint64_t read_physical_counter_64(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(value) : : "memory");
	return value;
}

/*
 * Return the counter-timer frequency from the CNTFRQ_EL0 register.
 */
static uint64_t read_counter_frequency(void)
{
    uint64_t frequency;

    __asm__ volatile("mrs %0, cntfrq_el0"
                     : "=r"(frequency));

    return frequency;
}

/*
 * Stop the physical timer.
 */
static inline void local_physical_timer_stop(void)
{
	const uint64_t disabled = 0U;

    /*
     * CNTP_CTL_EL0.ENABLE = 0. This deasserts the local timer PPI.
     * ISB to synchronize the registers.
     */
	__asm__ volatile("msr cntp_ctl_el0, %0\n\tisb"
			 :
			 : "r"(disabled)
			 : "memory");
}

/*
 * Arm the physical tiemr - not the virtual system timer, to the next deadline:
 * 1. Disable the timer before programming it.
 * 2. Program the deadline.
 * 3. Instruction barrier.
 * 4. Re-enable the timer.
 * 5. Instruction barrier.
 */
static inline void local_physical_timer_arm(uint64_t deadline)
{
	const uint64_t disabled = 0U;
	const uint64_t enabled = 1U;

	__asm__ volatile("msr cntp_ctl_el0, %0" : : "r"(disabled) : "memory");
	__asm__ volatile("msr cntp_cval_el0, %0" : : "r"(deadline) : "memory");
    // ISB to synchronize the registers.
	__asm__ volatile("isb" ::: "memory");
	__asm__ volatile("msr cntp_ctl_el0, %0" : : "r"(enabled) : "memory");
    __asm__ volatile("isb" ::: "memory");
}

/*
 * Convert microsecond to ticks.
 */
static inline uint64_t us_to_ticks(uint64_t usec)
{
	return (counter_frequency_hz * usec) / 1000000ULL;
}

/*
 * Convert ticks to nanosecond.
 */
static inline uint64_t ticks_to_ns(uint64_t ticks)
{
	// AArch64 GCC/Clang support 128-bit integer arithmetic.
	return (uint64_t)(((__uint128_t)ticks * 1000000000ULL) /
	    counter_frequency_hz);
}

/*
 * The barrier to make sure there are exactly CORE_COUNT workers finished or
 * ready per phase of testing.
 */
static void core_phase_barrier(void)
{
	unsigned int this_phase;

    // Protect count and logic below.
    k_mutex_lock(&phase_mutex, K_FOREVER);

    this_phase = phase_count;
    // Increment arrival counter.
    phase_arrived++;

    if (phase_arrived == CORE_COUNT) {
        // Last arrival resets the counter and move the phase to the next.
        phase_arrived = 0U;
        phase_count++;
        // Broadcast to waiting threads.
        k_condvar_broadcast(&phase_cond);
    } else {
        // Earlier arrivals waiting for the condition for the specific phase.
        while (this_phase == phase_count) {
            k_condvar_wait(&phase_cond,
                           &phase_mutex,
                           K_FOREVER);
        }
    }

    k_mutex_unlock(&phase_mutex);
}

/*
 * Quick Sort comparator.
 */
static int compare_u64(const void *a, const void *b)
{
    uint64_t lhs = *(const uint64_t *)a;
    uint64_t rhs = *(const uint64_t *)b;

    return (lhs > rhs) - (lhs < rhs);
}

/*
 * Return the sample at the given percentile.
 */
static uint64_t calculate_percentile(const uint64_t *samples,
                                     size_t count,
                                     unsigned int percentile_permille)
{
    size_t rank = (size_t)round(
        (double)percentile_permille * (double)count / 1000.0);

    if (rank < 1U) {
        rank = 1U;
    } else if (rank > count) {
        rank = count;
    }

    return samples[rank - 1U];
}

/*
 * Calculate stats after gathering samples.
 */
static void calculate_stats(uint64_t *samples, struct irq_stats *result)
{
	uint64_t min_value = UINT64_MAX;
	uint64_t max_value = 0U;
	double mean = 0.0;
	double m2 = 0.0;

	for (uint32_t i = 0U; i < SAMPLE_COUNT; i++) {
		const uint64_t value = samples[i];
		const double delta = (double)value - mean;

		if (value < min_value) {
			min_value = value;
		}
		if (value > max_value) {
			max_value = value;
		}

		// Welford's stable one-pass mean and variance calculation.
		mean += delta / (double)(i + 1U);
		m2 += delta * ((double)value - mean);
	}

	// Sort samples in ascending order.
    qsort(samples, SAMPLE_COUNT, sizeof(samples[0]), compare_u64);

	uint64_t median;
	if ((SAMPLE_COUNT & 1U) != 0U) {
		median = samples[SAMPLE_COUNT / 2U];
	} else {
		const uint64_t lower = samples[(SAMPLE_COUNT / 2U) - 1U];
		const uint64_t upper = samples[SAMPLE_COUNT / 2U];
		median = lower + ((upper - lower) / 2U);
	}

	result->min_ticks = min_value;
	result->max_ticks = max_value;
	result->average_ticks = (uint64_t)round(mean);
	result->median_ticks = median;
	result->stddev_milliticks = (uint64_t)round(
        sqrt(m2 / (double)(SAMPLE_COUNT - 1U)) * 1000.0);
    result->p95_ticks = calculate_percentile(samples, SAMPLE_COUNT, 950U);
    result->p997_ticks = calculate_percentile(samples, SAMPLE_COUNT, 997U);
}

/*
 * ISR of physical timer interrupt.
 */
static void physical_timer_isr(const void *arg)
{
	ARG_UNUSED(arg);

	// Immediately measure the entry time.
	const uint64_t isr_entry = read_physical_counter_64();
	const unsigned int cpu = arch_curr_cpu()->id;

    // Stop the timer.
	local_physical_timer_stop();

	struct core_context *ctx = &cores[cpu];

	if (!ctx->armed) {
        // Test is not in progress, no-op.
		return;
	}

	const uint32_t index = ctx->irq_count;
    // IRQ latency.
	const uint64_t latency = isr_entry - ctx->next_deadline;

	// Discard warm-up samples, retain exactly SAMPLE_COUNT observations.
	if (index >= WARMUP_COUNT && index < TOTAL_IRQ_COUNT) {
		ctx->samples[index - WARMUP_COUNT] = latency;
	}

	ctx->irq_count = index + 1U;

	if (ctx->irq_count < TOTAL_IRQ_COUNT) {
		// Fixed periodic deadline.
		uint64_t next = ctx->next_deadline + irq_period_ticks;
        const uint64_t now = read_physical_counter_64();

        // Count expired deadlines and skip forward.
        while (next <= now) {
            ctx->missed_periods++;
            next += irq_period_ticks;
        }

		ctx->next_deadline = next;
		local_physical_timer_arm(next);
	} else {
		// Done testing, release the semaphore.
		ctx->armed = false;
		k_sem_give(&ctx->irq_done);
	}
}

/*
 * Worker thread that simulates load.
 */
static void load_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	const unsigned int cpu = POINTER_TO_UINT(p1);
	struct core_context *ctx = &cores[cpu];

	__ASSERT(arch_curr_cpu()->id == cpu,
        "Load worker is not pinned to its requested core");

	while (atomic_get(&ctx->stop_load_thread) == 0) {
        // Dynamically adjust to load request.
		const unsigned int load =
            (unsigned int)atomic_get(&ctx->requested_load_percent);
        // Number of busy ticks per period.
		const uint64_t busy_ticks = (load_period_ticks * load) / 100U;
		const uint64_t start = read_physical_counter_64();

		while ((read_physical_counter_64() - start) < busy_ticks) {
			// Intentional core load - NOP keeps this thread in runnable state.
			__asm__ volatile("nop");
		}

		if (atomic_get(&ctx->stop_load_thread) != 0) {
            // Stop requested.
			break;
		}

        // Sleep till the next period.
		const unsigned int idle_ms =
			(LOAD_PERIOD_MS * (100U - load)) / 100U;
		if (idle_ms > 0U) {
			k_sleep(K_MSEC(idle_ms));
		}
	}
}

/**
 * Test worker thread entry.
 */
static void test_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	const unsigned int cpu = POINTER_TO_UINT(p1);
	struct core_context *ctx = &cores[cpu];

	__ASSERT(arch_curr_cpu()->id == cpu,
        "Test worker is not pinned to its requested core");

	// Start from a timer disabled state, then enable this core's local PPI.
	local_physical_timer_stop();
	irq_enable(ARM_TIMER_NON_SECURE_IRQ);

    // For each load level run test once.
	for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
		struct irq_stats *result = &ctx->results[level];
		const unsigned int requested_load = load_levels[level];

        // Set load for the load worker.
		atomic_set(&ctx->requested_load_percent,
                   (atomic_val_t)requested_load);
        // Allow the load worker to reach the requested load.
		k_sleep(K_MSEC(LOAD_SETTLE_PERIODS * LOAD_PERIOD_MS));
		
		result->status = 0;
        result->actual_load_permille = -1;
        result->missed_periods = 0U;

		ctx->irq_count = 0U;
		ctx->armed = true;
        ctx->missed_periods = 0U;
		k_sem_reset(&ctx->irq_done);

		// Testing phase starts.
		core_phase_barrier();

        // Starts core load measurement.
        result->actual_load_permille = cpu_load_get_cpu(cpu, true);
        if (result->actual_load_permille < 0) {
            printk("FAILED: cpu_load_get_cpu returns %d on core %u\n",
                   result->actual_load_permille, cpu);
			result->status = result->actual_load_permille;
		}

		ctx->next_deadline = read_physical_counter_64() + first_delay_ticks;
		local_physical_timer_arm(ctx->next_deadline);

		// Wait for test to finish (with a timeout).
		const int wait_rc = k_sem_take(&ctx->irq_done,
                                       K_SECONDS(MEASUREMENT_TIMEOUT_S));
		local_physical_timer_stop();
		ctx->armed = false;

        // Preserve the missed period count.
        result->missed_periods = ctx->missed_periods;

		if (wait_rc != 0 && result->status == 0) {
			result->status = -ETIMEDOUT;
		}

		// Get actual core load measurement.
		const int measured_load = cpu_load_get_cpu(cpu, false);
		if (measured_load < 0) {
			if (result->status == 0) {
				result->status = measured_load;
			}
            printk("FAILED: cpu_load_get_cpu returned %d on core %u\n",
                   measured_load, cpu);
		} else {
			result->actual_load_permille = measured_load;
		}

		// Wait for all cores to finish testing.
		core_phase_barrier();

		if (result->status == 0) {
			calculate_stats(ctx->samples, result);
		}

		// Wait for all cores to finish stats.
		core_phase_barrier();
	}

    // Load threads can stop.
	atomic_set(&ctx->stop_load_thread, 1);

	k_sem_give(&workers_done);
}

/*
 * Start a named thread that is pinned to the given core.
 */
static int start_pinned_thread(struct k_thread *thread,
                               k_thread_stack_t *stack,
                               size_t stack_size,
                               k_thread_entry_t entry,
                               unsigned int cpu,
                               int priority,
                               const char *name)
{
	k_tid_t tid = k_thread_create(thread, stack, stack_size, entry,
                                  UINT_TO_POINTER(cpu), NULL, NULL,
                                  priority, 0U, K_FOREVER);
	int rc = k_thread_cpu_pin(tid, (int)cpu);

	if (rc != 0) {
		return rc;
	}

	k_thread_name_set(tid, name);
	k_thread_start(tid);
	return 0;
}

/*
 * Print test result of one run.
 */
static void print_one_result(unsigned int cpu, unsigned int level,
			                 const struct irq_stats *result)
{
	const unsigned int requested = load_levels[level];

    printk("Core %u | requested load %u%% | ",
           cpu, requested);

	if (result->actual_load_permille >= 0) {
		printk("measured load %d.%d%% | ",
		       result->actual_load_permille / 10,
		       result->actual_load_permille % 10);
	} else {
		printk("measured load error %d | ", result->actual_load_permille);
	}

	if (result->status != 0) {
		printk("FAILED (%d)\n", result->status);
		return;
	}

	printk("Number of samples: %u\n", SAMPLE_COUNT);
	printk("  min     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
	       result->min_ticks, ticks_to_ns(result->min_ticks));
	printk("  max     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
	       result->max_ticks, ticks_to_ns(result->max_ticks));
	printk("  average : %" PRIu64 " ticks, %" PRIu64 " ns\n",
	       result->average_ticks, ticks_to_ns(result->average_ticks));
	printk("  median  : %" PRIu64 " ticks, %" PRIu64 " ns\n",
	       result->median_ticks, ticks_to_ns(result->median_ticks));
	printk("  std dev : %" PRIu64 ".%03" PRIu64 " ticks\n",
           result->stddev_milliticks / 1000U,
           result->stddev_milliticks % 1000U);
    printk("  P95     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
        result->p95_ticks, ticks_to_ns(result->p95_ticks));
    printk("  P99.7   : %" PRIu64 " ticks, %" PRIu64 " ns\n",
        result->p997_ticks, ticks_to_ns(result->p997_ticks));
    printk("  missed  : %u\n", result->missed_periods);
}

int main(void)
{
	// Regiester handler for the non-secure timer IRQ.
	IRQ_CONNECT(ARM_TIMER_NON_SECURE_IRQ,
		        ARM_TIMER_NON_SECURE_PRIO,
		        physical_timer_isr,
		        NULL,
		        ARM_TIMER_NON_SECURE_FLAGS);

	// Avoid periodic CPU-load diagnostics contaminating the result.
	cpu_load_log_control(false);

    const uint64_t cntfrq_hz = read_counter_frequency();
	counter_frequency_hz = sys_clock_hw_cycles_per_sec();
    if (counter_frequency_hz == 0U ||
        counter_frequency_hz != cntfrq_hz) {
        printk("ERROR: timer frequency mismatch: "
               "Zephyr=%" PRIu64 " Hz, CNTFRQ=%" PRIu64 " Hz\n",
               counter_frequency_hz, cntfrq_hz);
        return 0;
    }

	if (arch_num_cpus() != CORE_COUNT) {
		printk("ERROR: expected %u online CPUs, Zephyr reports %u.\n",
		       CORE_COUNT, arch_num_cpus());
		return 0;
	}

	irq_period_ticks = us_to_ticks(IRQ_PERIOD_US);
	first_delay_ticks = us_to_ticks(IRQ_FIRST_DELAY_US);
	load_period_ticks = us_to_ticks((uint64_t)LOAD_PERIOD_MS * 1000ULL);

	if (irq_period_ticks == 0U || first_delay_ticks == 0U ||
	    load_period_ticks == 0U) {
		printk("ERROR: CNTFRQ_EL0 frequency is too low for configured "
		       "intervals.\n");
		return 0;
	}

	// Semaphore to indicate test done, start at "locked".
	k_sem_init(&workers_done, 0U, CORE_COUNT);

    k_mutex_init(&phase_mutex);
    k_condvar_init(&phase_cond);

	for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        // Initial values of test contexts.
		k_sem_init(&cores[cpu].irq_done, 0U, 1U);
		atomic_set(&cores[cpu].requested_load_percent, 0);
		atomic_set(&cores[cpu].stop_load_thread, 0);
	}

    uint32_t core_frequency_hz = DT_PROP(DT_NODELABEL(cpu0), clock_frequency);

	printk("\n==============================================\n");
	printk("    Zephyr ARM 4-core local IRQ latency test\n");
	printk("==============================================\n");
    printk("Online CPUs        : %u\n", arch_num_cpus());
	printk("Counter frequency  : %" PRIu64 " Hz\n", counter_frequency_hz);
    printk("DT CPU frequency   : %u MHz\n", core_frequency_hz / 1000000U);
	printk("Physical timer IRQ : %u, priority %u\n",
	       ARM_TIMER_NON_SECURE_IRQ, ARM_TIMER_NON_SECURE_PRIO);
    printk("Zephyr tick rate   : %u Hz\n", CONFIG_SYS_CLOCK_TICKS_PER_SEC);
	printk("Samples/core/load  : %u (+ %u warm-up)\n",
	       SAMPLE_COUNT, WARMUP_COUNT);
	printk("IRQ period         : %u us\n", IRQ_PERIOD_US);
	printk("Load levels        : ");
    for (size_t i = 0; i < ARRAY_SIZE(load_levels); i++) {
        printk("%u%%%s", load_levels[i],
               (i + 1U < ARRAY_SIZE(load_levels)) ? " " : "\n");
    }

	// Start all per-core load workers first.
	for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
		int rc = start_pinned_thread(&load_threads[cpu], load_stacks[cpu],
                                     K_THREAD_STACK_SIZEOF(load_stacks[cpu]),
                                     load_worker, cpu, LOAD_THREAD_PRIORITY,
                                     "irq_load");
		if (rc != 0) {
			printk("ERROR: failed to start load worker on CPU %u: %d\n",
                   cpu, rc);
			return 0;
		}
	}

	// Start one pinned IRQ test thread on each core.
	for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
		int rc = start_pinned_thread(&bench_threads[cpu], bench_stacks[cpu],
                                     K_THREAD_STACK_SIZEOF(bench_stacks[cpu]),
                                     test_worker, cpu, TEST_THREAD_PRIORITY,
                                     "irq_bench");
		if (rc != 0) {
			printk("ERROR: failed to start pinned test worker on CPU %u: %d\n",
                   cpu, rc);
			return 0;
		}
	}

    // Signal worker threads to stop.
	for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
		k_sem_take(&workers_done, K_FOREVER);
	}
    // Signal load threads to stop and join them.
	for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
		atomic_set(&cores[cpu].stop_load_thread, 1);
        k_thread_join(&load_threads[cpu], K_FOREVER);
	}

	printk("\n=============== TEST RESULTS ===============\n");
	for (unsigned int i = 0U; i < LOAD_LEVEL_COUNT; i++) {
		printk("\n--- Requested CPU load: %u%% ---\n", load_levels[i]);
		for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
			print_one_result(cpu, i, &cores[cpu].results[i]);
		}
	}

	return 0;
}
