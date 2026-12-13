/*
 * RT-Thread SMP task preemption latency test.
 *
 * Intended hardware: Raspberry Pi 4B (4-core ARM Cortex-A72)
 *
 * Measurement details:
 *   - Timing source: ARM Counter-timer Virtual Count Register (CNTVCT_EL0),
 *     read directly as a 64-bit counter.
 *   - Producer-consumer handoff using semaphore, where the producer timestamp
 *     is taken immediately before rt_sem_release(event_sem) and the consumer
 *     timestamp is taken immediately after rt_sem_take(event_sem) returns.
 *   - Each core has one producer pinned to that core and one dedicated
 *     consumer. There are two variations for the consumers: pinned to each
 *     producer core (one-on-one pairing) and unpinned.
 *   - Simulate 5 different load levels from 0% to 90%, each level collecting
 *     SAMPLE_COUNT number of samples.
 */

#include <drivers/ofw.h>
#include <drivers/ofw_irq.h>
#include <drivers/pic.h>
#include <rtthread.h>
#include <rtatomic.h>
#include <rthw.h>

#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Build assumptions: ARM64, SMP, number of cores, primitives, etc.
#ifndef RT_USING_SMP
#error "This test requires RT_USING_SMP."
#endif

#if !defined(RT_CPUS_NR) || (RT_CPUS_NR != 4)
#error "Configure RT_CPUS_NR=4 for Raspberry Pi 4B."
#endif

#if !defined(RT_USING_CPU_USAGE_TRACER)
#error "Enable RT_USING_CPU_USAGE_TRACER for per-core load accounting."
#endif

#if !defined(RT_TICK_PER_SECOND) || (RT_TICK_PER_SECOND != 1000)
#error "This test expects the raspi4-64 BSP's 1000 Hz kernel tick."
#endif

#if !defined(RT_USING_SEMAPHORE)
#error "Enable RT-Thread semaphores."
#endif

#if !defined(RT_USING_PTHREADS)
#error "Enable RT_USING_PTHREADS for the mutex and condition variables."
#endif

#if !defined(RT_KLIBC_USING_VSNPRINTF_LONGLONG)
#error "Enable RT_KLIBC_USING_VSNPRINTF_LONGLONG for 64-bit result formatting."
#endif

#if !defined(RT_USING_STDC_ATOMIC) && !defined(RT_USING_HW_ATOMIC)
#error "Enable RT_USING_STDC_ATOMIC or RT_USING_HW_ATOMIC."
#endif

#if !defined(RT_USING_OFW) || !defined(RT_USING_PIC)
#error "Enable RT_USING_OFW and RT_USING_PIC for DT-to-PIC IRQ mapping."
#endif

#if RT_THREAD_PRIORITY_MAX <= 3
#error "RT_THREAD_PRIORITY_MAX must support priorities 1, 2, and 3."
#endif

#if !defined(__aarch64__)
#error "This test requires ARM64 (AArch64)."
#endif

#define CORE_COUNT                   4U

// Sample size and warm up size.
#define SAMPLE_COUNT                 50000U
#define WARMUP_COUNT                 100U
#define TOTAL_HANDOFF_COUNT          (SAMPLE_COUNT + WARMUP_COUNT)

// Pacing (1 millisecond) between each production, not measured into latency.
#define PRODUCER_PERIOD_MS           1U

// Each time slice of simulated load.
#define LOAD_PERIOD_MS               20U
#define LOAD_SETTLE_PERIODS          2U

// System counter frequency.
static uint64_t counter_frequency_hz;
// Calculate ticks per load period.
static uint64_t load_period_ticks;
// Increment for rt_thread_delay_until().
static rt_tick_t load_period_kernel_ticks;

// Timeout of each producer-consumer handoff.
#define HANDOFF_TIMEOUT_MS           1000U

#define THREAD_STACK_SIZE            4096U

// Avoid adding same-priority round-robin preemption.
#define THREAD_TIMESLICE_TICKS       0xFFFFFFFFU

// Priority: consumer <  producer < background load (lower = prioritized).
#define CONSUMER_THREAD_PRIORITY     1U
#define PRODUCER_THREAD_PRIORITY     2U
#define LOAD_THREAD_PRIORITY         3U

// Two test variations.
#define MODE_PINNED                  0U
#define MODE_UNPINNED                1U
#define AFFINITY_MODE_COUNT          2U

static const char *const affinity_mode_names[AFFINITY_MODE_COUNT] = {
    "PINNED",
    "UNPINNED",
};
#define THREAD_INSTANCE_COUNT        (CORE_COUNT * AFFINITY_MODE_COUNT)

#define ARRAY_SIZE(a)                (sizeof(a) / sizeof((a)[0]))

// Application-specific status values, kept separate from RT-Thread errors.
#define TEST_STATUS_TIMEOUT          (-1001)
#define TEST_STATUS_CANCELLED        (-1002)
#define TEST_STATUS_BAD_SAMPLE_COUNT (-1003)

// Load levels.
static const uint8_t load_levels[] = { 0U, 25U, 50U, 75U, 90U };
#define LOAD_LEVEL_COUNT             ARRAY_SIZE(load_levels)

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

// Per-mode IPC and timestamp.
struct handoff_runtime
{
    struct rt_semaphore event_sem;
    struct rt_semaphore consumed_sem;
    struct rt_semaphore consumer_ready_sem;

    rt_atomic_t cancelled;
    volatile uint64_t produced_timestamp;
};

// Runtime context for a pair of producer and consumer for both modes.
struct handoff_context
{
    // One set of IPC per mode.
    struct handoff_runtime runtime[AFFINITY_MODE_COUNT];

    // Samples for each load level.
    uint64_t samples[SAMPLE_COUNT];
    uint64_t same_core_samples[SAMPLE_COUNT];
    uint64_t cross_core_samples[SAMPLE_COUNT];

    // CPU usage counters captured when measuring starts.
    struct rt_cpu_usage_stats load_start_stats;

    struct handoff_stats results[LOAD_LEVEL_COUNT];
};
static struct handoff_context handoffs[CORE_COUNT];

// Struct for worker arguments.
struct worker_arg {
    unsigned int mode;
    unsigned int cpu;
};
static struct worker_arg worker_args[AFFINITY_MODE_COUNT][CORE_COUNT];

// Runtime context for the load thread per core.
struct core_load_context {
    // Used to pass requested load dynamically.
    rt_atomic_t requested_load_percent;
    // Signal stoppage in the load worker.
    rt_atomic_t stop_load_thread;
};
static struct core_load_context core_loads[CORE_COUNT];

// Static thread stacks.
static struct rt_thread producer_threads[THREAD_INSTANCE_COUNT];
static struct rt_thread consumer_threads[THREAD_INSTANCE_COUNT];
static struct rt_thread load_threads[CORE_COUNT];

// Aligned thread stacks.
static rt_uint8_t producer_stacks[THREAD_INSTANCE_COUNT][THREAD_STACK_SIZE]
    __attribute__((aligned(RT_ALIGN_SIZE)));
static rt_uint8_t consumer_stacks[THREAD_INSTANCE_COUNT][THREAD_STACK_SIZE]
    __attribute__((aligned(RT_ALIGN_SIZE)));
static rt_uint8_t load_stacks[CORE_COUNT][THREAD_STACK_SIZE]
    __attribute__((aligned(RT_ALIGN_SIZE)));

// Synchronization semaphores.
static struct rt_semaphore producers_done;
static struct rt_semaphore consumers_done;
static struct rt_semaphore load_threads_done;

// Used for phase synchronization.
static pthread_mutex_t phase_mutex;
static pthread_cond_t phase_cond;
static unsigned int phase_arrived;
static unsigned int phase_count;

// Static thread and semaphore names.
static const char *const producer_thread_names[AFFINITY_MODE_COUNT][CORE_COUNT] = {
    { "p0p", "p1p", "p2p", "p3p" },
    { "p0u", "p1u", "p2u", "p3u" },
};

static const char *const consumer_thread_names[AFFINITY_MODE_COUNT][CORE_COUNT] = {
    { "c0p", "c1p", "c2p", "c3p" },
    { "c0u", "c1u", "c2u", "c3u" },
};

static const char *const load_thread_names[CORE_COUNT] = {
    "load0", "load1", "load2", "load3",
};

static const char *const event_sem_names[AFFINITY_MODE_COUNT][CORE_COUNT] = {
    { "e0p0", "e0p1", "e0p2", "e0p3" },
    { "e0u0", "e0u1", "e0u2", "e0u3" },
};

static const char *const consumed_sem_names[AFFINITY_MODE_COUNT][CORE_COUNT] = {
    { "a0p0", "a0p1", "a0p2", "a0p3" },
    { "a0u0", "a0u1", "a0u2", "a0u3" },
};

static const char *const ready_sem_names[AFFINITY_MODE_COUNT][CORE_COUNT] = {
    { "r0p0", "r0p1", "r0p2", "r0p3" },
    { "r0u0", "r0u1", "r0u2", "r0u3" },
};

/*
 * Return the reading of the CNTPCT_EL0 register.
 * Forced inline to not add function overhead.
 */
static __attribute__((always_inline)) inline uint64_t read_physical_counter_64(void)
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
 * Convert ticks to nanosecond.
 */
static inline uint64_t ticks_to_ns(uint64_t ticks)
{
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
    int rc = pthread_mutex_lock(&phase_mutex);
    RT_ASSERT(rc == 0);

    this_phase = phase_count;
    // Increment arrival counter.
    phase_arrived++;

    if (phase_arrived == CORE_COUNT) {
        // Last arrival resets the counter and move the phase to the next.
        phase_arrived = 0U;
        phase_count++;
        // Broadcast to waiting threads.
        rc = pthread_cond_broadcast(&phase_cond);
        RT_ASSERT(rc == 0);
    } else {
        // Earlier arrivals waiting for the condition for the specific phase.
        while (this_phase == phase_count) {
            rc = pthread_cond_wait(&phase_cond, &phase_mutex);
            RT_ASSERT(rc == 0);
        }
    }

    rc = pthread_mutex_unlock(&phase_mutex);
    RT_ASSERT(rc == 0);
    (void)rc;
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
        (double)percentile_permille * (double)count / 1000U);

    if (rank < 1U) {
        rank = 1U;
    } else if (rank > count) {
        rank = count;
    }

    return samples[rank - 1U];
}

/*
 * Calculate stats for a set of integers.
 */
static void calculate_stats(uint64_t *samples,
                            size_t count,
                            struct latency_stats *result)
{
    uint64_t min_value = UINT64_MAX;
    uint64_t max_value = 0U;
    double mean = 0.0;
    double m2 = 0.0;
    size_t i;

    if (count == 0U) {
        return;
    }

    for (i = 0U; i < count; i++) {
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
    if ((count & 1U) != 0U){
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
    result->stddev_milliticks = (count > 1U && m2 > 0.0) ?
        (uint64_t)round(sqrt(m2 / (double)(count - 1U)) * 1000.0) : 0U;
    result->p95_ticks = calculate_percentile(samples, count, 950U);
    result->p997_ticks = calculate_percentile(samples, count, 997U);
}

/*
 * Return a snapshot of RT-Thread's per-core accounting counters.
 */
static struct rt_cpu_usage_stats cpu_usage_snapshot(void)
{
    struct rt_cpu_usage_stats snapshot;
    rt_cpu_t cpu = rt_cpu_index((int)rt_cpu_get_id());
    rt_base_t level;

    RT_ASSERT(cpu != RT_NULL);

    /*
     * Disable local IRQ to take the snapshot; no need for cross-core scheduler
     * lock with rt_hw_interrupt_disable().
     */
    level = rt_hw_local_irq_disable();
    snapshot = cpu->cpu_stat;
    rt_hw_local_irq_enable(level);

    return snapshot;
}

/*
 * Start core usage measurement by taking a snapshot.
 */
static void cpu_load_measure_start(struct handoff_context *ctx)
{
    ctx->load_start_stats = cpu_usage_snapshot();
}

/*
 * Stop core usage measurement by taking a snapshot and return the core load
 * during the period in permille.
 */
static int cpu_load_measure_stop(struct handoff_context *ctx)
{
    struct rt_cpu_usage_stats end_stats;
    rt_uint64_t user_delta;
    rt_uint64_t system_delta;
    rt_uint64_t idle_delta;
    rt_uint64_t busy_delta;
    rt_uint64_t total_delta;

    end_stats = cpu_usage_snapshot();

    // Unsigned subtraction intentionally handles counter wrap-around.
    user_delta = (rt_ubase_t)(end_stats.user - ctx->load_start_stats.user);
    system_delta =
        (rt_ubase_t)(end_stats.system - ctx->load_start_stats.system);
    idle_delta = (rt_ubase_t)(end_stats.idle - ctx->load_start_stats.idle);

    /*
     * In current RT-Thread src/clock.c, _update_process_times() updates
     * cpu_stat.user/system/idle; cpu_stat.irq is not updated by this path.
     */
    busy_delta = user_delta + system_delta;
    total_delta = busy_delta + idle_delta;

    if (total_delta == 0U) {
        return -RT_ERROR;
    }

    return (int)round((double)((__uint128_t)busy_delta * 1000U)
                      / (double)total_delta);
}

/*
 * Worker thread that simulates load.
 */
static void load_worker(void *parameter)
{
    const unsigned int cpu = (unsigned int)(rt_ubase_t)parameter;
    struct core_load_context *ctx = &core_loads[cpu];

    RT_ASSERT(rt_hw_cpu_id() == (int)cpu);

    // Absolute kernel-tick deadline for periodic load generation.
    rt_tick_t period_tick = rt_tick_get();

    while (rt_atomic_load(&ctx->stop_load_thread) == 0) {
        // Dynamically adjust to load request.
        const unsigned int load =
            (unsigned int)rt_atomic_load(&ctx->requested_load_percent);
        const uint64_t busy_ticks = (load_period_ticks * load) / 100U;
        const uint64_t start = read_physical_counter_64();

        while ((read_physical_counter_64() - start) < busy_ticks) {
            // Intentional core load - NOP keeps this thread in runnable state.
            __asm__ volatile("nop");
        }

        if (rt_atomic_load(&ctx->stop_load_thread) != 0) {
            // Stop requested.
            break;
        }

        /*
         * Wait until the next absolute period boundary to avoid accumulating
         * relative-delay drift.
         */
        rt_thread_delay_until(&period_tick,
                              load_period_kernel_ticks);
    }

    rt_sem_release(&load_threads_done);
}

/*
 * Consumer worker. One consumer is dedicated to each producer context.
 * In MODE_UNPINNED, this thread is created without a CPU pin and may execute
 * on any CPU. Its actual CPU is recorded for every measured handoff.
 */
static void consumer_worker(void *parameter)
{
    const struct worker_arg *arg = (const struct worker_arg *)parameter;
    const unsigned int mode = arg->mode;
    const unsigned int producer_cpu = arg->cpu;
    struct handoff_context *ctx = &handoffs[producer_cpu];
    struct handoff_runtime *runtime = &ctx->runtime[mode];

    for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
        struct handoff_stats *result = &ctx->results[level];

        for (uint32_t i = 0U; i < TOTAL_HANDOFF_COUNT; i++) {
            // Tell the producer this consumer is readying for the event.
            rt_err_t rc = rt_sem_release(&runtime->consumer_ready_sem);
            if (rc != RT_EOK) {
                goto out;
            }

            // Wait for the producer.
            rt_sem_take(&runtime->event_sem, RT_WAITING_FOREVER);

            // Timestamp is taken immediately after the event semaphore.
            const uint64_t consumed_timestamp = read_physical_counter_64();
            const unsigned int consumer_cpu = (unsigned int)rt_hw_cpu_id();
            const uint64_t latency =
                consumed_timestamp - runtime->produced_timestamp;

            // Producer have cancelled after a handoff timeout.
            if (rt_atomic_load(&runtime->cancelled) != 0U) {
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
            if (rt_sem_release(&runtime->consumed_sem) != RT_EOK) {
                rt_atomic_store(&runtime->cancelled, 1);
                goto out;
            }
        }
    }

out:
    rt_sem_release(&consumers_done);
}

/*
 * Producer worker, pinned to its corresponding core.
 * It generates one event at a time and waits for its consumer's acknowledgment
 * before producing the next event. The measured interval lasts only from the
 * event semaphore give to take, which excludes producer pacing and data
 * processing.
 */
static void producer_worker(void *parameter)
{
    const struct worker_arg *arg = (const struct worker_arg *)parameter;
    const unsigned int mode = arg->mode;
    const unsigned int cpu = arg->cpu;
    struct handoff_context *ctx = &handoffs[cpu];
    struct handoff_runtime *runtime = &ctx->runtime[mode];
    struct core_load_context *load_ctx = &core_loads[cpu];
    bool consumer_failed = false;

    RT_ASSERT(rt_hw_cpu_id() == (int)cpu);

    for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
        struct handoff_stats *result = &ctx->results[level];
        const unsigned int requested_load = load_levels[level];

        result->status = 0;
        result->actual_load_permille = -1;
        result->same_core_sample_count = 0U;
        result->cross_core_sample_count = 0U;
        // Set load for the load worker.
        memset(result->consumer_cpu_count, 0, sizeof(result->consumer_cpu_count));

        rt_atomic_store(&load_ctx->requested_load_percent, requested_load);

        // Allow the load worker to reach the requested load.
        rt_thread_mdelay(LOAD_SETTLE_PERIODS * LOAD_PERIOD_MS);

        // Align the start of each load-level measurement across producers.
        core_phase_barrier();

        // Starts core load measurement.
        cpu_load_measure_start(ctx);

        // Testing phase starts.
        core_phase_barrier();

        if (consumer_failed) {
            result->status = TEST_STATUS_CANCELLED;
        } else {
            for (uint32_t i = 0U; i < TOTAL_HANDOFF_COUNT; i++)
            {
                // Pace events - this delay is outside the measured interval.
                rt_thread_mdelay(PRODUCER_PERIOD_MS);

                /*
                 * Avoid producing while the consumer is still handling the
                 * previous event and has not returned to its wait loop.
                 */
                rt_err_t rc = rt_sem_take(&runtime->consumer_ready_sem,
                                          (rt_int32_t)rt_tick_from_millisecond(
                                              HANDOFF_TIMEOUT_MS));
                if (rc != RT_EOK) {
                    // If the handoff timed out, halt testing.
                    result->status = TEST_STATUS_TIMEOUT;
                    consumer_failed = true;
                    rt_atomic_store(&runtime->cancelled, 1);
                    rt_sem_release(&runtime->event_sem);
                    break;
                }

                // Take start time immediately before semaphore give.
                runtime->produced_timestamp = read_physical_counter_64();
                // Wake the consumer to take a timestamp.
                rc = rt_sem_release(&runtime->event_sem);
                if (rc != RT_EOK) {
                    result->status = (int)rc;
                    consumer_failed = true;
                    rt_atomic_store(&runtime->cancelled, 1);
                    break;
                }

                // Wait until the consumer has processed a sample.
                rc = rt_sem_take(&runtime->consumed_sem,
                                 (rt_int32_t)rt_tick_from_millisecond(
                                     HANDOFF_TIMEOUT_MS));
                if (rc != RT_EOK) {
                    /*
                     * If the handoff timed out, halt testing and ask consumer
                     * to cancel.
                     */
                    result->status = TEST_STATUS_TIMEOUT;
                    consumer_failed = true;
                    rt_atomic_store(&runtime->cancelled, 1);
                    rt_sem_release(&runtime->event_sem);
                    break;
                }
            }
        }

        // Get actual core load measurement.
        int measured_load = cpu_load_measure_stop(ctx);
        if (measured_load < 0) {
            if (result->status == 0) {
                result->status = measured_load;
            }
            rt_kprintf(
                "FAILED: cpu_load_measure_stop returned %d on core %u\n",
                measured_load, cpu);
        } else {
            result->actual_load_permille = measured_load;
        }

        // Verify that every measured hand-off was classified once.
        if (result->status == 0) {
            const uint32_t classified_samples =
                result->same_core_sample_count +
                result->cross_core_sample_count;

            if (classified_samples != SAMPLE_COUNT) {
                rt_kprintf("ERROR: sample count mismatch on core %u: "
                           "expected %u, got same-core %u cross-core %u\n",
                           cpu,
                           (unsigned int)SAMPLE_COUNT,
                           result->same_core_sample_count,
                           result->cross_core_sample_count);
                result->status = TEST_STATUS_BAD_SAMPLE_COUNT;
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

    rt_sem_release(&producers_done);
}

/*
 * Start a named thread that is pinned to the given core.
 */
static rt_err_t start_pinned_thread(struct rt_thread *thread,
                                    void *stack,
                                    rt_uint32_t stack_size,
                                    void (*entry)(void *parameter),
                                    void *parameter,
                                    rt_uint8_t priority,
                                    const char *name,
                                    unsigned int bind_cpu)
{
    rt_err_t rc;

    rc = rt_thread_init(thread,
                        name,
                        entry,
                        parameter,
                        stack,
                        stack_size,
                        priority,
                        THREAD_TIMESLICE_TICKS);
    if (rc != RT_EOK) {
        return rc;
    }

    // Binding happens before starting in RT-Thread.
    rc = rt_thread_control(thread,
                           RT_THREAD_CTRL_BIND_CPU,
                           (void *)(rt_ubase_t)bind_cpu);
    if (rc != RT_EOK) {
        rt_thread_detach(thread);
        return rc;
    }

    return rt_thread_startup(thread);
}

/*
 * Start a named thread that is unpinned.
 */
static rt_err_t start_unpinned_thread(struct rt_thread *thread,
                                      void *stack,
                                      rt_uint32_t stack_size,
                                      void (*entry)(void *parameter),
                                      void *parameter,
                                      rt_uint8_t priority,
                                      const char *name)
{
    rt_err_t rc = rt_thread_init(thread,
                                 name,
                                 entry,
                                 parameter,
                                 stack,
                                 stack_size,
                                 priority,
                                 THREAD_TIMESLICE_TICKS);
    if (rc != RT_EOK) {
        return rc;
    }

    return rt_thread_startup(thread);
}

/*
 * Initiate all runtime contexts.
 */
static rt_err_t initialize_runtime_objects(void)
{
    // Synchronization primitives.
    if (rt_sem_init(&producers_done,
                    "producerdone",
                    0U,
                    RT_IPC_FLAG_PRIO) != RT_EOK) {
        return -RT_ERROR;
    }
    if (rt_sem_init(&consumers_done,
                    "consumerdone",
                    0U,
                    RT_IPC_FLAG_PRIO) != RT_EOK) {
        return -RT_ERROR;
    }
    if (rt_sem_init(&load_threads_done,
                    "loaddone", 0U,
                    RT_IPC_FLAG_PRIO) != RT_EOK) {
        return -RT_ERROR;
    }
    if (pthread_mutex_init(&phase_mutex, RT_NULL) != 0) {
        return -RT_ERROR;
    }
    if (pthread_cond_init(&phase_cond, RT_NULL) != 0) {
        (void)pthread_mutex_destroy(&phase_mutex);
        return -RT_ERROR;
    }
    phase_arrived = 0U;
    phase_count = 0U;

    // Init contexts that are per mode and per core. 
    for (unsigned int mode = 0U; mode < AFFINITY_MODE_COUNT; mode++) {
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            struct handoff_context *ctx = &handoffs[cpu];
            struct handoff_runtime *runtime = &ctx->runtime[mode];

            // Ensure the runtime object is zeroed before semaphore init.
            memset(runtime, 0, sizeof(*runtime));

            if (rt_sem_init(&runtime->event_sem,
                            event_sem_names[mode][cpu],
                            0U,
                            RT_IPC_FLAG_PRIO) != RT_EOK) {
                return -RT_ERROR;
            }
            if (rt_sem_init(&runtime->consumed_sem,
                            consumed_sem_names[mode][cpu],
                            0U,
                            RT_IPC_FLAG_PRIO) != RT_EOK) {
                return -RT_ERROR;
            }
            if (rt_sem_init(&runtime->consumer_ready_sem,
                            ready_sem_names[mode][cpu],
                            0U,
                            RT_IPC_FLAG_PRIO) != RT_EOK) {
                return -RT_ERROR;
            }

            worker_args[mode][cpu].mode = mode;
            worker_args[mode][cpu].cpu = cpu;
        }
    }

    return RT_EOK;
}

/*
 * Reset handoff measurement data.
 */
static void initialize_handoff_results(void)
{
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        struct handoff_context *ctx = &handoffs[cpu];

        memset(ctx->samples, 0, sizeof(ctx->samples));
        memset(ctx->same_core_samples, 0, sizeof(ctx->same_core_samples));
        memset(ctx->cross_core_samples, 0, sizeof(ctx->cross_core_samples));
        memset(ctx->results, 0, sizeof(ctx->results));

        for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
            ctx->results[level].actual_load_permille = -1;
            ctx->results[level].status = 0;
        }
    }
}

/*
 * Print stats of one set of latency distribution.
 */
static void print_latency_stats(const char *label,
                                const struct latency_stats *stats,
                                uint32_t count)
{
    if (count == 0U) {
        rt_kprintf("%s: no samples\n", label);
        return;
    }

    rt_kprintf("%s (%u samples):\n", label, count);
    rt_kprintf("  min     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
               stats->min_ticks, ticks_to_ns(stats->min_ticks));
    rt_kprintf("  max     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
               stats->max_ticks, ticks_to_ns(stats->max_ticks));
    rt_kprintf("  average : %" PRIu64 " ticks, %" PRIu64 " ns\n",
               stats->average_ticks, ticks_to_ns(stats->average_ticks));
    rt_kprintf("  median  : %" PRIu64 " ticks, %" PRIu64 " ns\n",
               stats->median_ticks, ticks_to_ns(stats->median_ticks));
    rt_kprintf("  std dev : %" PRIu64 ".%03" PRIu64 " ticks\n",
               stats->stddev_milliticks / 1000U,
               stats->stddev_milliticks % 1000U);
    rt_kprintf("  P95     : %" PRIu64 " ticks, %" PRIu64 " ns\n",
               stats->p95_ticks, ticks_to_ns(stats->p95_ticks));
    rt_kprintf("  P99.7   : %" PRIu64 " ticks, %" PRIu64 " ns\n",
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

    rt_kprintf("Producer core %u | requested load %u%% | ",
               producer_cpu, requested);

    if (result->actual_load_permille >= 0) {
        rt_kprintf("measured load %d.%d%% | ",
                   result->actual_load_permille / 10,
                   result->actual_load_permille % 10);
    } else {
        rt_kprintf("measured load error %d | ", result->actual_load_permille);
    }

    if (result->status != 0) {
        rt_kprintf("FAILED (%d)\n", result->status);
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

    rt_kprintf("Consumer CPU distribution (measured samples):\n");
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        rt_kprintf("  Core %u            : %u\n",
                   cpu, result->consumer_cpu_count[cpu]);
    }
    rt_kprintf("  Same-core handoffs  : %u\n",
               result->same_core_sample_count);
    rt_kprintf("  Cross-core handoffs : %u\n",
               result->cross_core_sample_count);
}

/*
 * Stop load workers and wait for them to acknowledge.
 */
static void stop_load_workers(unsigned int started_count)
{
    for (unsigned int cpu = 0U; cpu < started_count; cpu++) {
        rt_atomic_store(&core_loads[cpu].stop_load_thread, 1);
    }
    for (unsigned int cpu = 0U; cpu < started_count; cpu++) {
        rt_sem_take(&load_threads_done, RT_WAITING_FOREVER);
    }
}

int main(void)
{
    counter_frequency_hz = read_counter_frequency();
    if (counter_frequency_hz == 0U) {
        rt_kprintf("ERROR: CNTFRQ_EL0 returned zero.\n");
        return -1;
    }

    load_period_ticks = us_to_ticks((uint64_t)LOAD_PERIOD_MS * 1000ULL);
    if (load_period_ticks == 0U) {
        rt_kprintf("ERROR: Generic Timer frequency is too low for load "
                   "period.\n");
        return -1;
    }

    load_period_kernel_ticks = rt_tick_from_millisecond(LOAD_PERIOD_MS);
    if (load_period_kernel_ticks == 0U) {
        rt_kprintf("ERROR: LOAD_PERIOD_MS converted to zero kernel ticks.\n");
        return -1;
    }

    rt_err_t rc = initialize_runtime_objects();
    if (rc != RT_EOK) {
        rt_kprintf("ERROR: failed to initialize runtime objects (%d).\n", rc);
        return -1;
    }

    // Load worker context.
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
       rt_atomic_store(&core_loads[cpu].requested_load_percent, 0);
       rt_atomic_store(&core_loads[cpu].stop_load_thread, 0);
    }

    rt_kprintf("\n================================================\n");
    rt_kprintf("  RT-Thread ARM 4-core preemption latency test\n");
    rt_kprintf("================================================\n");
    rt_kprintf("Configured CPUs     : %u\n", (unsigned int)RT_CPUS_NR);
    rt_kprintf("Counter frequency   : %llu Hz\n",
               (unsigned long long)counter_frequency_hz);
    rt_kprintf("Producer priority   : %u\n", PRODUCER_THREAD_PRIORITY);
    rt_kprintf("Consumer priority   : %u\n", CONSUMER_THREAD_PRIORITY);
    rt_kprintf("Load priority       : %u\n", LOAD_THREAD_PRIORITY);
    rt_kprintf("Producer pacing     : %u ms\n", PRODUCER_PERIOD_MS);
    rt_kprintf("RT-Thread tick rate : %u Hz\n",
               (unsigned int)RT_TICK_PER_SECOND);
    rt_kprintf("Samples/core/load   : %u (+ %u warm-up)\n",
               SAMPLE_COUNT, WARMUP_COUNT);
    rt_kprintf("Load levels         : ");
    for (unsigned int i = 0U; i < LOAD_LEVEL_COUNT; i++) {
        rt_kprintf("%u%%%s", load_levels[i],
                   (i + 1U < LOAD_LEVEL_COUNT) ? " " : "\n");
    }

    // Start all per-core load workers first.
    unsigned int load_threads_started = 0U;
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        rt_err_t rc = start_pinned_thread(&load_threads[cpu],
                                          load_stacks[cpu],
                                          THREAD_STACK_SIZE,
                                          load_worker,
                                          (void *)(rt_ubase_t)cpu,
                                          LOAD_THREAD_PRIORITY,
                                          load_thread_names[cpu],
                                          cpu);
        if (rc != RT_EOK) {
            rt_kprintf("ERROR: failed to start load worker on core %u: %d\n",
                       cpu, rc);
            return rc;
        }
        load_threads_started++;
    }

    // Run pinned and unpinned consumer modes.
    for (unsigned int mode = 0U; mode < AFFINITY_MODE_COUNT; mode++)
    {
        phase_arrived = 0U;
        initialize_handoff_results();

        rt_kprintf("\n================ %s CONSUMERS ================\n",
                   affinity_mode_names[mode]);

        // Start consumers first to block on production.
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            const unsigned int slot = mode * CORE_COUNT + cpu;

            // Pinning depends on mode.
            rt_err_t rc;
            if (mode == MODE_PINNED) {
                rc = start_pinned_thread(&consumer_threads[slot],
                                         consumer_stacks[slot],
                                         THREAD_STACK_SIZE,
                                         consumer_worker,
                                         &worker_args[mode][cpu],
                                         CONSUMER_THREAD_PRIORITY,
                                         consumer_thread_names[mode][cpu],
                                         cpu);
            } else {
                rc = start_unpinned_thread(&consumer_threads[slot],
                                           consumer_stacks[slot],
                                           THREAD_STACK_SIZE,
                                           consumer_worker,
                                           &worker_args[mode][cpu],
                                           CONSUMER_THREAD_PRIORITY,
                                           consumer_thread_names[mode][cpu]);
            }

            if (rc != RT_EOK) {
                rt_kprintf("ERROR: failed to start consumer on core %u: %d\n",
                           cpu, rc);
                stop_load_workers(load_threads_started);
                return -1;
            }
        }

        // Start producers, one per core.
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            const unsigned int slot = mode * CORE_COUNT + cpu;

            rc = start_pinned_thread(&producer_threads[slot],
                                     producer_stacks[slot],
                                     THREAD_STACK_SIZE,
                                     producer_worker,
                                     &worker_args[mode][cpu],
                                     PRODUCER_THREAD_PRIORITY,
                                     producer_thread_names[mode][cpu],
                                     cpu);
            if (rc != RT_EOK)
            {
                rt_kprintf("ERROR: failed to start producer on core %u: %d\n",
                           cpu, rc);
                stop_load_workers(load_threads_started);
                return -1;
            }
        }

        // Wait until all producers and consumers to finish.
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            rt_sem_take(&producers_done, RT_WAITING_FOREVER);
        }
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            rt_sem_take(&consumers_done, RT_WAITING_FOREVER);
        }

        for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
            rt_kprintf("\n--- Requested CPU load: %u%% ---\n",
                       load_levels[level]);
            for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
                print_one_result(cpu, level, &handoffs[cpu].results[level]);
            }
        }
    }

    // Stop load workers.
    stop_load_workers(load_threads_started);

    return 0;
}
