/*
 * Zephyr SMP task preemption latency test.
 *
 * Intended hardware: Raspberry Pi 4B (4-core ARM Cortex-A72)
 *
 * Measurement details:
 *   - Timing source: ARM Counter-timer Physical Count Register (CNTPCT_EL0),
 *     read directly as a 64-bit counter.
 *   - Producer-consumer handoff using semaphore, where the producer timestamp
 *     is taken immediately before k_sem_give(event_sem) and the consumer
 *     timestamp is taken immediately after k_sem_take(event_sem) returns.
 *   - Each core has one producer pinned to that core and one dedicated
 *     consumer. There are two variations for the consumers: pinned to each
 *     producer core (one-on-one pairing) and unpinned.
 *   - Simulate 5 different load levels from 0% to 90%, each level collecting
 *     SAMPLE_COUNT number of samples.
 */

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Required before arch_interface.h to avoid circular include.
#include <zephyr/irq.h>
#include <zephyr/arch/arch_interface.h>
#include <zephyr/devicetree.h>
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

#define CORE_COUNT                 4U

// Sample size and warm up size.
#define SAMPLE_COUNT               50000U
#define WARMUP_COUNT               100U
#define TOTAL_HANDOFF_COUNT        (SAMPLE_COUNT + WARMUP_COUNT)

// Pacing (1 millisecond) between each production, not measured into latency.
#define PRODUCER_PERIOD_MS         1U

// Each time slice of simulated load.
#define LOAD_PERIOD_MS             20U
#define LOAD_SETTLE_PERIODS        2U

// Timeout of each producer-consumer handoff.
#define HANDOFF_TIMEOUT_S          1U

#define THREAD_STACK_SIZE          4096U

// Priority: consumer <  producer < background load (lower = prioritized).
#define CONSUMER_THREAD_PRIORITY   K_PRIO_PREEMPT(1)
#define PRODUCER_THREAD_PRIORITY   K_PRIO_PREEMPT(2)
#define LOAD_THREAD_PRIORITY       K_PRIO_PREEMPT(3)

// Two test variations.
#define MODE_PINNED                0U
#define MODE_UNPINNED              1U
#define AFFINITY_MODE_COUNT        2U

static const char *const affinity_mode_names[AFFINITY_MODE_COUNT] = {
    "PINNED",
    "UNPINNED",
};
#define THREAD_INSTANCE_COUNT      (CORE_COUNT * AFFINITY_MODE_COUNT)

// Load levels.
static const uint8_t load_levels[] = { 0U, 25U, 50U, 75U, 90U };
#define LOAD_LEVEL_COUNT ARRAY_SIZE(load_levels)

BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS == CORE_COUNT,
             "Set CONFIG_MP_MAX_NUM_CPUS=4 for this test.");

// Latency stats for hand-offs.
struct latency_stats {
    uint64_t min_ticks;
    uint64_t max_ticks;
    uint64_t average_ticks;
    uint64_t median_ticks;
    uint64_t stddev_milliticks;
    uint64_t p95_ticks;
    uint64_t p997_ticks;
};

// Final results for one load level on one core.
struct handoff_stats {
    // Statistics across all handoffs.
    struct latency_stats handoff_stats;

    // Statistics grouped by the core on which the consumer ran.
    struct latency_stats same_core_stats;
    struct latency_stats cross_core_stats;

    // Number of consumer wakeups observed on each core.
    uint32_t consumer_cpu_count[CORE_COUNT];

    // Sample counts for the placement-specific stats.
    uint32_t same_core_sample_count;
    uint32_t cross_core_sample_count;

    int actual_load_permille;
    int status;
};

// Runtime context for a pair of producer and consumer.
struct handoff_context {
    // The event to measure hand-off latency.
    struct k_sem event_sem;
    // Wait for consumer to process stats.
    struct k_sem consumed_sem;
    // Wait for consumer to be ready to consume the event.
    struct k_sem consumer_ready_sem;

    atomic_t cancelled;
    uint64_t produced_timestamp;
    // Samples for each load level.
    uint64_t samples[SAMPLE_COUNT];
    uint64_t same_core_samples[SAMPLE_COUNT];
    uint64_t cross_core_samples[SAMPLE_COUNT];

    struct handoff_stats results[LOAD_LEVEL_COUNT];
};
static struct handoff_context handoffs[CORE_COUNT];

// Runtime context for the load thread per core.
struct core_load_context {
    atomic_t requested_load_percent;
    // Atomic flag to signal stop.
    atomic_t stop_load_thread;
};
static struct core_load_context core_loads[CORE_COUNT];

// Static thread stacks.
static struct k_thread producer_threads[THREAD_INSTANCE_COUNT];
static struct k_thread consumer_threads[THREAD_INSTANCE_COUNT];
static struct k_thread load_threads[CORE_COUNT];

K_THREAD_STACK_ARRAY_DEFINE(producer_stacks, THREAD_INSTANCE_COUNT,
                            THREAD_STACK_SIZE);
K_THREAD_STACK_ARRAY_DEFINE(consumer_stacks, THREAD_INSTANCE_COUNT,
                            THREAD_STACK_SIZE);
K_THREAD_STACK_ARRAY_DEFINE(load_stacks, CORE_COUNT, THREAD_STACK_SIZE);

static struct k_sem producers_done;
static struct k_sem consumers_done;

// Used for phase synchronization.
static struct k_mutex phase_mutex;
static struct k_condvar phase_cond;
static unsigned int phase_arrived;
static unsigned int phase_count;

// Clock frequency.
static uint64_t counter_frequency_hz;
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
 * Convert microsecond to ticks.
 */
static inline uint64_t us_to_ticks(uint64_t usec)
{
	return (counter_frequency_hz * usec) / 1000000ULL;
}

/*
 * Convert ticks to microsecond.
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
        // Broadcast to condition waiter.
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
        (double)percentile_permille * (double)count / 1000.0
    );

    if (rank < 1U) {
        rank = 1U;
    } else if (rank > count) {
        rank = count;
    }

    return samples[rank - 1U];
}

/*
 * Calculate stats for one sample set.
 */
static void calculate_stats(uint64_t *samples,
                            size_t count,
                            struct latency_stats *result)
{
    if (count == 0U) {
        return;
    }

    uint64_t min_value = UINT64_MAX;
    uint64_t max_value = 0U;
    double mean = 0.0;
    double m2 = 0.0;

    for (size_t i = 0U; i < count; i++) {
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
    qsort(samples, count, sizeof(samples[0]), compare_u64);

    uint64_t median;
    if ((count & 1U) != 0U) {
        median = samples[count / 2U];
    } else {
        const uint64_t lower = samples[(count / 2U) - 1U];
        const uint64_t upper = samples[count / 2U];
        median = lower + ((upper - lower) / 2U);
    }

    result->min_ticks = min_value;
    result->max_ticks = max_value;
    result->average_ticks = (uint64_t)round(mean);
    result->median_ticks = median;
    result->stddev_milliticks = (count > 1U) ?
        (uint64_t)round(sqrt(m2 / (double)(count - 1U)) * 1000.0) : 0U;
    result->p95_ticks = calculate_percentile(samples, count, 950U);
    result->p997_ticks = calculate_percentile(samples, count, 997U);
}

/*
 * Worker thread that simulates load.
 */
static void load_worker(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    const unsigned int cpu = POINTER_TO_UINT(p1);
    struct core_load_context *ctx = &core_loads[cpu];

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

/*
 * Consumer worker. One consumer is dedicated to each producer context.
 * In MODE_UNPINNED, this thread is created without a CPU pin and may execute
 * on any CPU. Its actual CPU is recorded for every measured handoff.
 */
static void consumer_worker(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    const unsigned int producer_cpu = POINTER_TO_UINT(p1);
    struct handoff_context *ctx = &handoffs[producer_cpu];

    for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
        struct handoff_stats *result = &ctx->results[level];

        for (uint32_t i = 0U; i < TOTAL_HANDOFF_COUNT; i++) {
            // Tell the producer this consumer is readying for the event.
            k_sem_give(&ctx->consumer_ready_sem);

            // Wait for the producer.
            k_sem_take(&ctx->event_sem, K_FOREVER);

            // Timestamp is taken immediately after the event semaphore.
            const uint64_t consumed_timestamp = read_physical_counter_64();
            const unsigned int consumer_cpu = arch_curr_cpu()->id;
            const uint64_t latency =
                consumed_timestamp - ctx->produced_timestamp;

            // Producer have cancelled after a handoff timeout.
            if (atomic_get(&ctx->cancelled) != 0) {
                goto out;
            }

            if (i >= WARMUP_COUNT) {
                const uint32_t sample_index = i - WARMUP_COUNT;

                ctx->samples[sample_index] = latency;
                result->consumer_cpu_count[consumer_cpu]++;

                if (consumer_cpu == producer_cpu) {
                    // Same-core hand-off.
                    ctx->same_core_samples[
                        result->same_core_sample_count++] = latency;
                } else {
                    // Cross-core hand-off.
                    ctx->cross_core_samples[
                        result->cross_core_sample_count++] = latency;
                }
            }

            // Signal the producer only after the sample has been recorded.
            k_sem_give(&ctx->consumed_sem);
        }
    }

out:
    k_sem_give(&consumers_done);
}

/*
 * Producer worker, pinned to its corresponding core.
 * It generates one event at a time and waits for its consumer's acknowledgment
 * before producing the next event. The measured interval lasts only from the
 * event semaphore give to take, which excludes producer pacing and data
 * processing.
 */
static void producer_worker(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    const unsigned int cpu = POINTER_TO_UINT(p1);
    struct handoff_context *ctx = &handoffs[cpu];
    struct core_load_context *load_ctx = &core_loads[cpu];
    bool consumer_failed = false;

    __ASSERT(arch_curr_cpu()->id == cpu,
             "Producer is not pinned to its requested core");

    for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
        struct handoff_stats *result = &ctx->results[level];
        const unsigned int requested_load = load_levels[level];

        result->status = 0;
        result->actual_load_permille = -1;
        result->same_core_sample_count = 0U;
        result->cross_core_sample_count = 0U;
        // Set load for the load worker.
        atomic_set(&load_ctx->requested_load_percent,
                   (atomic_val_t)requested_load);

        // Allow the load worker to reach the requested load.
        k_sleep(K_MSEC(LOAD_SETTLE_PERIODS * LOAD_PERIOD_MS));

        // Align the start of each load-level measurement across producers.
        core_phase_barrier();

        // Starts core load measurement.
        const int load_reset_rc = cpu_load_get_cpu(cpu, true);
        if (load_reset_rc < 0) {
            printk("FAILED: cpu_load_get_cpu returns %d on core %u\n",
                   load_reset_rc, cpu);
            result->status = load_reset_rc;
        }

        // Testing phase starts.
        core_phase_barrier();

        if (consumer_failed) {
            result->status = -ECANCELED;
        } else {
            for (uint32_t i = 0U; i < TOTAL_HANDOFF_COUNT; i++) {
                // Pace events - this delay is outside the measured interval.
                k_sleep(K_MSEC(PRODUCER_PERIOD_MS));

                /*
                 * Avoid producing while the consumer is still handling the
                 * previous event and has not returned to its wait loop.
                 */
                int rc = k_sem_take(&ctx->consumer_ready_sem,
                                    K_SECONDS(HANDOFF_TIMEOUT_S));
                if (rc != 0) {
                    // If the handoff timed out, halt testing.
                    result->status = -ETIMEDOUT;
                    consumer_failed = true;
                    atomic_set(&ctx->cancelled, 1);
                    k_sem_give(&ctx->event_sem);
                    break;
                }

                // Take start time immediately before semaphore give.
                ctx->produced_timestamp = read_physical_counter_64();
                // Wake the consumer to take a timestamp.
                k_sem_give(&ctx->event_sem);

                // Wait until the consumer has processed a sample.
                rc = k_sem_take(&ctx->consumed_sem,
                                K_SECONDS(HANDOFF_TIMEOUT_S));
                if (rc != 0) {
                    /*
                     * If the handoff timed out, halt testing and ask consumer
                     * to cancel.
                     */
                    result->status = -ETIMEDOUT;
                    consumer_failed = true;
                    atomic_set(&ctx->cancelled, 1);
                    k_sem_give(&ctx->event_sem);
                    break;
                }
            }
        }

        // Get actual core load measurement.
        const int measured_load = cpu_load_get_cpu(cpu, false);
        if (measured_load < 0) {
            if (result->status == 0) {
                result->status = measured_load;
            }
        } else {
            result->actual_load_permille = measured_load;
        }

        // Verify that every measured hand-off was classified once.
        if (result->status == 0) {
            const uint32_t classified_samples =
                result->same_core_sample_count +
                result->cross_core_sample_count;

            if (classified_samples != SAMPLE_COUNT) {
                printk("ERROR: sample count mismatch on core %u: "
                       "expected %u, got same-core %u cross-core %u\n",
                       cpu,
                       SAMPLE_COUNT,
                       result->same_core_sample_count,
                       result->cross_core_sample_count);
                result->status = -EIO;
            } else {
                // Stats for all hand-offs.
                calculate_stats(ctx->samples, SAMPLE_COUNT,
                                &result->handoff_stats);
                // Stats for same-core hand-offs.
                calculate_stats(ctx->same_core_samples,
                                result->same_core_sample_count,
                                &result->same_core_stats);
                // Stats for cross-core hand-offs.
                calculate_stats(ctx->cross_core_samples,
                                result->cross_core_sample_count,
                                &result->cross_core_stats);
            }
        }

        // Do not begin the next load level until all stats are complete.
        core_phase_barrier();
    }

    k_sem_give(&producers_done);
}

/*
 * Start a named thread that is pinned to the given core.
 */
static int start_pinned_thread(struct k_thread *thread,
                               k_thread_stack_t *stack,
                               size_t stack_size,
                               k_thread_entry_t entry,
                               unsigned int producer_cpu,
                               int priority,
                               const char *name)
{
	k_tid_t tid = k_thread_create(thread, stack, stack_size, entry,
                                  UINT_TO_POINTER(producer_cpu), NULL, NULL,
                                  priority, 0U, K_FOREVER);
	int rc = k_thread_cpu_pin(tid, (int)producer_cpu);

	if (rc != 0) {
		return rc;
	}

	k_thread_name_set(tid, name);
	k_thread_start(tid);
	return 0;
}

/*
 * Start a named thread that is unpinned.
 */
static int start_unpinned_thread(struct k_thread *thread,
                                 k_thread_stack_t *stack,
                                 size_t stack_size,
                                 k_thread_entry_t entry,
                                 unsigned int producer_cpu,
                                 int priority,
                                 const char *name)
{
	k_tid_t tid = k_thread_create(thread, stack, stack_size, entry,
                                  UINT_TO_POINTER(producer_cpu), NULL, NULL,
                                  priority, 0U, K_FOREVER);
	k_thread_name_set(tid, name);
	k_thread_start(tid);
	return 0;
}

/*
 * Print stats of one set of latency distribution.
 */
static void print_latency_stats(const char *label,
                                const struct latency_stats *stats,
                                uint32_t count)
{
    if (count == 0U) {
        printk("%s: no samples\n", label);
        return;
    }

    printk("%s (%u samples):\n", label, count);
    printk("  min     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
           stats->min_ticks, ticks_to_ns(stats->min_ticks));
    printk("  max     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
           stats->max_ticks, ticks_to_ns(stats->max_ticks));
    printk("  average : %" PRIu64 " ticks, %" PRIu64 " ns\n",
           stats->average_ticks, ticks_to_ns(stats->average_ticks));
    printk("  median  : %" PRIu64 " ticks, %" PRIu64 " ns\n",
           stats->median_ticks, ticks_to_ns(stats->median_ticks));
    printk("  std dev : %" PRIu64 ".%03" PRIu64 " ticks\n",
           stats->stddev_milliticks / 1000U,
           stats->stddev_milliticks % 1000U);
    printk("  P95     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
           stats->p95_ticks, ticks_to_ns(stats->p95_ticks));
    printk("  P99.7   : %" PRIu64 " ticks, %" PRIu64 " ns\n",
           stats->p997_ticks, ticks_to_ns(stats->p997_ticks));
}


/*
 * Print test result of one run.
 */
static void print_one_result(unsigned int producer_cpu,
                             unsigned int level,
                             const struct handoff_stats *result)
{
    const unsigned int requested = load_levels[level];

    printk("Producer core %u | requested load %u%% | ",
           producer_cpu, requested);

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

    print_latency_stats("Handoff statistics",
                        &result->handoff_stats,
                        SAMPLE_COUNT);
    print_latency_stats("Same-core statistics",
                        &result->same_core_stats,
                        result->same_core_sample_count);
    print_latency_stats("Cross-core statistics",
                        &result->cross_core_stats,
                        result->cross_core_sample_count);

    printk("Consumer CPU distribution (measured samples):\n");
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        printk("  Core %u            : %u\n",
               cpu, result->consumer_cpu_count[cpu]);
    }
    printk("  Same-core handoffs  : %u\n",
           result->same_core_sample_count);
    printk("  Cross-core handoffs : %u\n",
           result->cross_core_sample_count);
}

/*
 * Initialize one mode's producer-consumer pair context for all cores.
 */
static void initialize_handoff_contexts(void)
{
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        struct handoff_context *ctx = &handoffs[cpu];

        memset(ctx, 0, sizeof(*ctx));
        k_sem_init(&ctx->event_sem, 0U, 1U);
        k_sem_init(&ctx->consumed_sem, 0U, 1U);
        k_sem_init(&ctx->consumer_ready_sem, 0U, 1U);
        atomic_set(&ctx->cancelled, 0);

        for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
            ctx->results[level].actual_load_permille = -1;
            ctx->results[level].status = 0;
        }
    }
}

int main(void)
{
    const uint32_t core_frequency_hz =
        DT_PROP(DT_NODELABEL(cpu0), clock_frequency);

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

    load_period_ticks = us_to_ticks((uint64_t)LOAD_PERIOD_MS * 1000ULL);
    if (load_period_ticks == 0U) {
        printk("ERROR: Generic Timer frequency is too low for load period.\n");
        return 0;
    }

    cpu_load_log_control(false);

    k_sem_init(&producers_done, 0U, CORE_COUNT);
    k_sem_init(&consumers_done, 0U, CORE_COUNT);
    k_mutex_init(&phase_mutex);
    k_condvar_init(&phase_cond);

    // Load worker context.
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        atomic_set(&core_loads[cpu].requested_load_percent, 0);
        atomic_set(&core_loads[cpu].stop_load_thread, 0);
    }

    printk("\n===============================================\n");
    printk("   Zephyr ARM 4-core preemption latency test\n");
    printk("===============================================\n");
    printk("Online CPUs        : %u\n", arch_num_cpus());
    printk("Counter frequency  : %" PRIu64 " Hz\n", counter_frequency_hz);
    printk("DT CPU frequency   : %u MHz\n", core_frequency_hz / 1000000U);
    printk("Producer priority  : %d\n", PRODUCER_THREAD_PRIORITY);
    printk("Consumer priority  : %d\n", CONSUMER_THREAD_PRIORITY);
    printk("Load priority      : %d\n", LOAD_THREAD_PRIORITY);
    printk("Producer pacing    : %u ms\n",
           PRODUCER_PERIOD_MS);
    printk("Zephyr tick rate   : %u Hz\n", CONFIG_SYS_CLOCK_TICKS_PER_SEC);
    printk("Samples/pair/load  : %u (+ %u warm-up)\n",
           SAMPLE_COUNT, WARMUP_COUNT);
    printk("Load levels        : ");
    for (size_t i = 0; i < ARRAY_SIZE(load_levels); i++) {
        printk("%u%%", load_levels[i]);
        if (i < ARRAY_SIZE(load_levels) - 1) {
            printk(" ");
        } else {
            printk("\n");
        }
    }
 
    // Start all per-core load workers first.
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        int rc = start_pinned_thread(&load_threads[cpu], load_stacks[cpu],
                                     K_THREAD_STACK_SIZEOF(load_stacks[cpu]),
                                     load_worker, cpu, LOAD_THREAD_PRIORITY,
                                     "preemption_load");
        if (rc != 0) {
            printk("ERROR: failed to start load worker on CPU %u: %d\n",
                   cpu, rc);
            return 0;
        }
    }

    // Run two modes.
    for (unsigned int mode = 0U; mode < AFFINITY_MODE_COUNT; mode++) {
        phase_arrived = 0U;
        phase_count = 0U;
        initialize_handoff_contexts();

        printk("\n================ %s CONSUMERS ================\n",
               affinity_mode_names[mode]);

        // Start consumers first to block on production.
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            const unsigned int slot = mode * CORE_COUNT + cpu;

            // Pinning depends on mode.
            int rc;
            if (mode == MODE_PINNED) {
                rc = start_pinned_thread(&consumer_threads[slot],
                                         consumer_stacks[slot],
                                         K_THREAD_STACK_SIZEOF(
                                             consumer_stacks[slot]),
                                         consumer_worker,
                                         cpu,
                                         CONSUMER_THREAD_PRIORITY,
                                         "preemption_consumer");
            } else {
                rc = start_unpinned_thread(&consumer_threads[slot],
                                           consumer_stacks[slot],
                                           K_THREAD_STACK_SIZEOF(
                                               consumer_stacks[slot]),
                                           consumer_worker,
                                           cpu,
                                           CONSUMER_THREAD_PRIORITY,
                                           "preemption_consumer");
            }

            if (rc != 0) {
                printk("ERROR: failed to start consumer on core %u: %d\n",
                       cpu, rc);
                return 0;
            }
        }

        // Start producers, one per core.
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            const unsigned int slot = mode * CORE_COUNT + cpu;
            int rc = start_pinned_thread(&producer_threads[slot],
                                         producer_stacks[slot],
                                         K_THREAD_STACK_SIZEOF(
                                             producer_stacks[slot]),
                                         producer_worker,
                                         cpu,
                                         PRODUCER_THREAD_PRIORITY,
                                         "preemption_producer");
            if (rc != 0) {
                printk("ERROR: failed to start producer on core %u: %d\n",
                       cpu, rc);
                return 0;
            }
        }

        // Wait until all producers and consumers to finish.
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            k_sem_take(&producers_done, K_FOREVER);
        }
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            k_sem_take(&consumers_done, K_FOREVER);
        }

        // Join the finishing threads before reusing the handoff contexts.
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            const unsigned int slot = mode * CORE_COUNT + cpu;

            k_thread_join(&producer_threads[slot], K_FOREVER);
            k_thread_join(&consumer_threads[slot], K_FOREVER);
        }

        for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
            printk("\n--- Requested CPU load: %u%% ---\n", load_levels[level]);
            for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
                print_one_result(cpu, level, &handoffs[cpu].results[level]);
            }
        }
    }

    // Signal load threads to stop and join them.
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        atomic_set(&core_loads[cpu].stop_load_thread, 1);
        k_thread_join(&load_threads[cpu], K_FOREVER);
    }

    return 0;
}
