/*
 * RT-Thread IRQ (Interrupt Request) entry latency performance test using ARM
 * generic virtual timer interrupts.
 *
 * Intended hardware: Raspberry Pi 4B (4-core ARM Cortex-A72)
 *
 * Measurement details:
 
 *   - Timing source: ARM Counter-timer Virtual Count Register (CNTVCT_EL0),
 *     read directly as a 64-bit counter.
 *   - Interrupt firing: per-core non-secure EL1 virtual timer comparator
 *     (CNTV_CVAL_EL0), which fires the local virtual-timer PPI
 *     (Private Peripheral Interrupt, GIC INTID 27) when the deadline is met.
 *   - RT-Thread's system timer on the standard raspi4-64 arm_arch_timer path
 *     uses the non-secure EL1 physical timer (CNTP_*) and its physical-timer
 *     PPI (GIC INTID 30). This test therefore uses the separate virtual-timer
 *     PPI (GIC INTID 27) and does not reprogram RT-Thread's kernel timer.
 *   - Simulate 5 different load levels from 0% to 90%, each level collecting
 *     SAMPLE_COUNT number of samples.
 */

#include <drivers/ofw.h>
#include <drivers/ofw_irq.h>
#include <drivers/pic.h>
#include <rtthread.h>
#include <rtatomic.h>
#include <rthw.h>

#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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

#if !defined(RT_USING_SEMAPHORE) || !defined(RT_USING_MUTEX)
#error "Enable RT-Thread semaphores and mutexes."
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

#if !defined(__aarch64__)
#error "This test requires ARM64 (AArch64)."
#endif

#define CORE_COUNT                  4U

/*
 * ARM Generic Timer DT interrupt order:
 *   0: secure physical timer       (GIC INTID 29)
 *   1: non-secure physical timer   (GIC INTID 30; RT-Thread tick)
 *   2: virtual timer               (GIC INTID 27; used by this test)
 *   3: hypervisor physical timer   (GIC INTID 26)
 *
 * rt_ofw_get_irq() translates the DT/GIC hardware interrupt into the
 * RT-Thread PIC virtual IRQ.
 */
#define VIRTUAL_TIMER_DT_IRQ_INDEX  2
#define VIRTUAL_TIMER_GIC_INTID     27U

// Sample size and warm up size.
#define SAMPLE_COUNT                50000U
#define WARMUP_COUNT                100U
#define TOTAL_IRQ_COUNT             (SAMPLE_COUNT + WARMUP_COUNT)

// 1000 IRQ per second.
#define IRQ_PERIOD_US               1000U
// 1ms initial delay for the first deadline per test.
#define IRQ_FIRST_DELAY_US          1000U

// Each time slice of simulated load.
#define LOAD_PERIOD_MS              20U
#define LOAD_SETTLE_PERIODS         2U

// Dynamically set timer irq number.
static int irq_latency_timer_virq = -1;
// System counter frequency.
static uint64_t counter_frequency_hz;
// Calculate ticks per load period.
static uint64_t load_period_ticks;
// Tick per IRQ firing period.
static uint64_t irq_period_ticks;
// Tick for the first delay before the first IRQ.
static uint64_t first_delay_ticks;
// Increment for rt_thread_delay_until().
static rt_tick_t load_period_kernel_ticks;

// Timeout of each test.
#define MEASUREMENT_TIMEOUT_S       60U

// Thread stack size for static allocation.
#define THREAD_STACK_SIZE           4096U

// Define priorities, simulated load has lower priority than the tester.
#define TEST_THREAD_PRIORITY        1U
#define LOAD_THREAD_PRIORITY        2U

// Time slice for the thread - 1 second.
#define THREAD_TIME_SLICE_TICKS     RT_TICK_PER_SECOND

// Load levels.
static const uint8_t load_levels[] = { 0U, 25U, 50U, 75U, 90U };
#define LOAD_LEVEL_COUNT            (sizeof(load_levels) / sizeof(load_levels[0]))

#if RT_THREAD_PRIORITY_MAX <= LOAD_THREAD_PRIORITY
#error "RT_THREAD_PRIORITY_MAX must provide priorities 1 and 2."
#endif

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
    // Used to pass requested load dynamically.
    rt_atomic_t requested_load_percent;
    // Signal stoppage in the load worker.
    rt_atomic_t stop_load_thread;
    struct rt_semaphore irq_done;
    struct rt_cpu_usage_stats load_start_stats;
    struct irq_stats results[LOAD_LEVEL_COUNT];
};
static struct core_context cores[CORE_COUNT];

// Static thread structures.
static struct rt_thread bench_threads[CORE_COUNT];
static struct rt_thread load_threads[CORE_COUNT];

// Aligned thread stacks.
static rt_uint8_t test_stacks[CORE_COUNT][THREAD_STACK_SIZE]
    __attribute__((aligned(RT_ALIGN_SIZE)));
static rt_uint8_t load_stacks[CORE_COUNT][THREAD_STACK_SIZE]
    __attribute__((aligned(RT_ALIGN_SIZE)));

// Synchronize workers.
static struct rt_semaphore workers_done;
static struct rt_semaphore load_workers_done;

// Used for phase synchronization.
static pthread_mutex_t phase_mutex;
static pthread_cond_t phase_cond;
static unsigned int phase_arrived;
static unsigned int phase_count;

/*
 * Return the reading of the CNTVCT_EL0 register.
 * Forced inline to not add function overhead.
 */
static __attribute__((always_inline)) inline uint64_t read_virtual_counter_64(void)
{
    uint64_t value;

	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(value) : : "memory");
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
 * Stop the virtual timer.
 */
static inline void local_virtual_timer_stop(void)
{
    const uint64_t disabled = 0U;

    /*
     * CNTV_CTL_EL0.ENABLE = 0. This deasserts the local timer PPI.
     * ISB to synchronize the registers.
     */
	__asm__ volatile("msr cntv_ctl_el0, %0\n\tisb"
			 :
			 : "r"(disabled)
			 : "memory");
}

/*
 * Resolve the ARM generic virtual timer PPI from the device tree.
 */
static int resolve_virtual_timer_irq(void)
{
    struct rt_ofw_node *timer_np = rt_ofw_find_node_by_path("/timer");
    if (timer_np == RT_NULL) {
        rt_kprintf("ERROR: ARM generic timer DT node /timer not found.\n");
        return -RT_ERROR;
    }

    if (!rt_ofw_node_is_compatible(timer_np, "arm,armv8-timer")) {
        rt_kprintf("ERROR: /timer is not compatible with arm,armv8-timer.\n");
        rt_ofw_node_put(timer_np);
        return -RT_EINVAL;
    }

    /*
     * rt_ofw_get_irq() parses the timer node's interrupt specifier and maps its
     * GIC hardware INTID into RT-Thread's global PIC virtual IRQ namespace.
     */
    int irq = rt_ofw_get_irq(timer_np, VIRTUAL_TIMER_DT_IRQ_INDEX);
    rt_ofw_node_put(timer_np);

    if (irq < 0) {
        rt_kprintf("ERROR: failed to map virtual timer GIC PPI %u: %d\n",
                   VIRTUAL_TIMER_GIC_INTID, irq);
        return irq;
    }

    return irq;
}

/*
 * Arm the virtual tiemr - not the physical system timer, to the next deadline:
 * 1. Disable the timer before programming it.
 * 2. Program the deadline.
 * 3. Instruction barrier.
 * 4. Re-enable the timer.
 * 5. Instruction barrier.
 */
static inline void local_virtual_timer_arm(uint64_t deadline)
{
    const uint64_t disabled = 0U;
    const uint64_t enabled = 1U;

    __asm__ volatile("msr cntv_ctl_el0, %0" : : "r"(disabled) : "memory");
    __asm__ volatile("msr cntv_cval_el0, %0" : : "r"(deadline) : "memory");
    // ISB to synchronize the registers.
    __asm__ volatile("isb" ::: "memory");
    __asm__ volatile("msr cntv_ctl_el0, %0" : : "r"(enabled) : "memory");
    __asm__ volatile("isb" ::: "memory");
}

/*
 * Verifies the virtual timer is in use and counting.
 */
static bool virtual_counter_is_running(void)
{
    const uint64_t start = read_virtual_counter_64();
    unsigned int i;

    for (i = 0U; i < 10000U; i++) {
        if (read_virtual_counter_64() != start)
        {
            return true;
        }
    }
    return false;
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
 * Calculate stats for a set of integers, set is of SAMPLE_COUNT size.
 */
static void calculate_stats(uint64_t *samples, struct irq_stats *result)
{
    uint64_t min_value = UINT64_MAX;
    uint64_t max_value = 0U;
    double mean = 0.0;
    double m2 = 0.0;
    uint32_t i;

    for (i = 0U; i < SAMPLE_COUNT; i++) {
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
static void cpu_load_measure_start(struct core_context *ctx)
{
    ctx->load_start_stats = cpu_usage_snapshot();
}

/*
 * Stop core usage measurement by taking a snapshot and return the core load
 * during the period in permille.
 */
static int cpu_load_measure_stop(struct core_context *ctx)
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
 * ISR of virtual timer interrupt.
 */
static void virtual_timer_isr(int vector, void *parameter)
{
    RT_UNUSED(vector);
    RT_UNUSED(parameter);

    // Immediately measure the entry time.
    const uint64_t isr_entry = read_virtual_counter_64();
    const unsigned int cpu = (unsigned int)rt_cpu_get_id();

    // Stop the timer.
    local_virtual_timer_stop();

    struct core_context *ctx = &cores[cpu];
    if (!ctx->armed) {
        // Test is not in progress, no-op.
        return;
    }

    uint32_t index = ctx->irq_count;
    // IRQ latency.
    uint64_t latency = isr_entry - ctx->next_deadline;

    // Discard warm-up samples, retain exactly SAMPLE_COUNT observations.
    if (index >= WARMUP_COUNT && index < TOTAL_IRQ_COUNT) {
        ctx->samples[index - WARMUP_COUNT] = latency;
    }

    ctx->irq_count = index + 1U;

    if (ctx->irq_count < TOTAL_IRQ_COUNT) {
        uint64_t next = ctx->next_deadline + irq_period_ticks;
        const uint64_t now = read_virtual_counter_64();

        // Count expired deadlines and skip forward.
        while (next <= now) {
            ctx->missed_periods++;
            next += irq_period_ticks;
        }

        ctx->next_deadline = next;
        local_virtual_timer_arm(next);
    } else {
        ctx->armed = false;
        rt_sem_release(&ctx->irq_done);
    }
}

/*
 * Worker thread that simulates load.
 */
static void load_worker(void *parameter)
{
    const unsigned int cpu_id = (unsigned int)(rt_ubase_t)parameter;
    struct core_context *ctx = &cores[cpu_id];

    RT_ASSERT((unsigned int)rt_cpu_get_id() == cpu_id);

    // Absolute kernel-tick deadline for periodic load generation.
    rt_tick_t period_tick = rt_tick_get();

    while (rt_atomic_load(&ctx->stop_load_thread) == 0) {
        // Dynamically adjust to load request.
        const unsigned int load =
            (unsigned int)rt_atomic_load(&ctx->requested_load_percent);
        const uint64_t busy_ticks = (load_period_ticks * load) / 100U;
        const uint64_t start = read_virtual_counter_64();

        while ((read_virtual_counter_64() - start) < busy_ticks) {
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

    rt_sem_release(&load_workers_done);
}

/**
 * Test worker thread entry.
 */
static void test_worker(void *parameter)
{
    const unsigned int cpu = (unsigned int)(rt_ubase_t)parameter;
    struct core_context *ctx = &cores[cpu];

    RT_ASSERT((unsigned int)rt_cpu_get_id() == cpu);

    // Start from a timer disabled state, then enable this core's local PPI.
    local_virtual_timer_stop();
    rt_hw_interrupt_umask(irq_latency_timer_virq);

    // For each load level run test once.
    for (unsigned int level = 0U; level < LOAD_LEVEL_COUNT; level++) {
        struct irq_stats *result = &ctx->results[level];
        const unsigned int requested_load = load_levels[level];

        // Set load for the load worker.
        rt_atomic_store(&ctx->requested_load_percent,
                        (rt_atomic_t)requested_load);
        // Allow the load worker to reach the requested load.
        rt_thread_mdelay((rt_int32_t)(LOAD_SETTLE_PERIODS * LOAD_PERIOD_MS));

        result->status = 0;
        result->actual_load_permille = -1;
        result->missed_periods = 0U;

        ctx->irq_count = 0U;
        ctx->armed = true;
        ctx->missed_periods = 0U;
        rt_sem_control(&ctx->irq_done, RT_IPC_CMD_RESET, RT_NULL);

        // Testing phase starts.
        core_phase_barrier();

        // Starts core load measurement.
        cpu_load_measure_start(ctx);

        ctx->next_deadline = read_virtual_counter_64() + first_delay_ticks;
        local_virtual_timer_arm(ctx->next_deadline);

        // Wait for test to finish (with a timeout).
        rt_err_t wait_rc = rt_sem_take(&ctx->irq_done,
                                       (rt_int32_t)rt_tick_from_millisecond(
                                           MEASUREMENT_TIMEOUT_S * 1000U));
        local_virtual_timer_stop();
        ctx->armed = false;

        // Preserve the missed period count.
        result->missed_periods = ctx->missed_periods;

        if (wait_rc != RT_EOK) {
            result->status = -RT_ETIMEOUT;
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

        // Wait for all cores to finish testing.
        core_phase_barrier();

        if (result->status == 0) {
            calculate_stats(ctx->samples, result);
        }

        // Wait for all cores to finish stats.
        core_phase_barrier();
    }

    // Load threads can stop.
    rt_atomic_store(&ctx->stop_load_thread, 1);

    rt_sem_release(&workers_done);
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
    rt_err_t rc = rt_thread_init(thread,
                                 name,
                                 entry,
                                 parameter,
                                 stack,
                                 stack_size,
                                 priority,
                                 THREAD_TIME_SLICE_TICKS);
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
 * Print test result of one run.
 */
static void print_one_result(unsigned int cpu,
                             unsigned int level,
                             const struct irq_stats *result)
{
    const unsigned int requested = load_levels[level];

    rt_kprintf("Core %u | requested load %u%% | ", cpu, requested);

    if (result->actual_load_permille >= 0){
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

    rt_kprintf("Number of samples: %u\n", SAMPLE_COUNT);
    rt_kprintf("  min     : %llu ticks, %llu ns\n",
               (unsigned long long)result->min_ticks,
               (unsigned long long)ticks_to_ns(result->min_ticks));
    rt_kprintf("  max     : %llu ticks, %llu ns\n",
               (unsigned long long)result->max_ticks,
               (unsigned long long)ticks_to_ns(result->max_ticks));
    rt_kprintf("  average : %llu ticks, %llu ns\n",
               (unsigned long long)result->average_ticks,
               (unsigned long long)ticks_to_ns(result->average_ticks));
    rt_kprintf("  median  : %llu ticks, %llu ns\n",
               (unsigned long long)result->median_ticks,
               (unsigned long long)ticks_to_ns(result->median_ticks));
    rt_kprintf("  std dev : %llu.%03llu ticks\n",
               (unsigned long long)(result->stddev_milliticks / 1000U),
               (unsigned long long)(result->stddev_milliticks % 1000U));
    rt_kprintf("  P95     : %llu ticks, %llu ns\n",
               (unsigned long long)result->p95_ticks,
               (unsigned long long)ticks_to_ns(result->p95_ticks));
    rt_kprintf("  P99.7   : %llu ticks, %llu ns\n",
               (unsigned long long)result->p997_ticks,
               (unsigned long long)ticks_to_ns(result->p997_ticks));
    rt_kprintf("  missed  : %u\n", result->missed_periods);
}

int main(void)
{
    const uint64_t cntfrq_hz = read_counter_frequency();

    if (cntfrq_hz == 0U) {
        rt_kprintf("ERROR: CNTFRQ_EL0 returned zero.\n");
        return -RT_ERROR;
    }

    counter_frequency_hz = cntfrq_hz;

    // Verify CNTVCT_EL0 advances.
    if (!virtual_counter_is_running()) {
        rt_kprintf("ERROR: CNTVCT_EL0 did not advance; verify the virtual "
                   "counter and timer are enabled for EL1.\n");
        return -RT_ERROR;
    }

    irq_period_ticks = us_to_ticks(IRQ_PERIOD_US);
    first_delay_ticks = us_to_ticks(IRQ_FIRST_DELAY_US);
    load_period_ticks = us_to_ticks((uint64_t)LOAD_PERIOD_MS * 1000ULL);
    load_period_kernel_ticks = rt_tick_from_millisecond(LOAD_PERIOD_MS);

    if (irq_period_ticks == 0U || first_delay_ticks == 0U ||
        load_period_ticks == 0U || load_period_kernel_ticks == 0U) {
        rt_kprintf("ERROR: generic timer frequency is too low.\n");
        return -RT_ERROR;
    }

    /*
     * Resolve GIC PPI 27 to RT-Thread's virtual IRQ before attaching or
     * unmasking it. RT APIs use the PIC virtual IRQ, not the GIC INTID.
     */
    irq_latency_timer_virq = resolve_virtual_timer_irq();
    if (irq_latency_timer_virq < 0) {
        rt_kprintf("ERROR: cannot resolve virtual-timer IRQ.\n");
        return irq_latency_timer_virq;
    }

    // Attach the shared handler once; each CPU unmasks its local PPI. */
    rt_err_t irq_rc = rt_pic_attach_irq(irq_latency_timer_virq,
                                        virtual_timer_isr,
                                        RT_NULL,
                                        "irq_latency",
                                        RT_IRQ_F_NONE);
    if (irq_rc != RT_EOK) {
        rt_kprintf("ERROR: failed to attach virtual-timer ISR: %d\n", irq_rc);
        return irq_rc;
    }

    if (rt_sem_init(&workers_done, "workerdone", 0U,
                    RT_IPC_FLAG_FIFO) != RT_EOK ||
        rt_sem_init(&load_workers_done, "loaddone", 0U,
                    RT_IPC_FLAG_FIFO) != RT_EOK) {
        rt_kprintf("ERROR: failed to initialize test semaphores.\n");
        return -RT_ERROR;
    }

    int rc = pthread_mutex_init(&phase_mutex, RT_NULL);
    if (rc != 0) {
        rt_kprintf("ERROR: pthread_mutex_init failed: %d\n", rc);
        return -RT_ERROR;
    }
    rc = pthread_cond_init(&phase_cond, RT_NULL);
    if (rc != 0) {
        rt_kprintf("ERROR: pthread_cond_init failed: %d\n", rc);
        pthread_mutex_destroy(&phase_mutex);
        return -RT_ERROR;
    }

    static const char *const irq_sem_names[CORE_COUNT] = {
        "irq0", "irq1", "irq2", "irq3"};

    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        if (rt_sem_init(&cores[cpu].irq_done,
                        irq_sem_names[cpu],
                        0U,
                        RT_IPC_FLAG_FIFO) != RT_EOK) {
            rt_kprintf("ERROR: failed to initialize irq semaphore for CPU %u."
                       "\n", cpu);
            return -RT_ERROR;
        }

        rt_atomic_store(&cores[cpu].requested_load_percent, 0);
        rt_atomic_store(&cores[cpu].stop_load_thread, 0);
    }

    rt_kprintf("\n===============================================\n");
    rt_kprintf("  RT-Thread ARM 4-core local IRQ latency test\n");
    rt_kprintf("===============================================\n");
    rt_kprintf("Configured CPUs     : %u\n", (unsigned int)RT_CPUS_NR);
    rt_kprintf("Counter frequency   : %llu Hz\n",
               (unsigned long long)counter_frequency_hz);
    rt_kprintf("Timer source        : virtual timer PPI %u\n",
               VIRTUAL_TIMER_GIC_INTID);
    rt_kprintf("RT-Thread IRQ       : %d (PIC virtual IRQ)\n",
               irq_latency_timer_virq);
    rt_kprintf("RT-Thread tick rate : %u Hz\n",
               (unsigned int)RT_TICK_PER_SECOND);
    rt_kprintf("Samples/core/load   : %u (+ %u warm-up)\n",
               SAMPLE_COUNT, WARMUP_COUNT);
    rt_kprintf("IRQ period          : %u us\n", IRQ_PERIOD_US);
    rt_kprintf("Load levels         : ");
    for (unsigned int i = 0U; i < LOAD_LEVEL_COUNT; i++) {
        rt_kprintf("%u%%%s", load_levels[i],
                   (i + 1U < LOAD_LEVEL_COUNT) ? " " : "\n");
    }

    // Start all per-core load workers first.
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        rt_err_t rc = start_pinned_thread(&load_threads[cpu],
                                          load_stacks[cpu],
                                          THREAD_STACK_SIZE,
                                          load_worker,
                                          (void *)(rt_ubase_t)cpu,
                                          LOAD_THREAD_PRIORITY,
                                          "irqload",
                                          cpu);
        if (rc != RT_EOK) {
            rt_kprintf("ERROR: failed to start load worker on core %u: %d\n",
                       cpu, rc);
            return rc;
        }
    }

    // Start one pinned IRQ test thread on each core.
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        rt_err_t rc = start_pinned_thread(&bench_threads[cpu],
                                          test_stacks[cpu],
                                          THREAD_STACK_SIZE,
                                          test_worker,
                                          (void *)(rt_ubase_t)cpu,
                                          TEST_THREAD_PRIORITY,
                                          "irqtest",
                                          cpu);
        if (rc != RT_EOK) {
            rt_kprintf("ERROR: failed to start pinned test worker on CPU %u: "
                       "%d\n", cpu, rc);
            return rc;
        }
    }

    // Wait for all workers to exit.
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        rt_err_t rc = rt_sem_take(&workers_done, RT_WAITING_FOREVER);
        if (rc != RT_EOK) {
            rt_kprintf("ERROR: workers_done wait failed: %d\n", rc);
            return rc;
        }
    }

    // Signal load threads to stop.
    for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
        rt_err_t rc = rt_sem_take(&load_workers_done, RT_WAITING_FOREVER);
        if (rc != RT_EOK){
            rt_kprintf("ERROR: load_workers_done wait failed: %d\n", rc);
            return rc;
        }
    }

    pthread_cond_destroy(&phase_cond);
    pthread_mutex_destroy(&phase_mutex);

    rt_kprintf("\n=============== TEST RESULTS ===============\n");
    for (unsigned int i = 0U; i < LOAD_LEVEL_COUNT; i++) {
        rt_kprintf("\n--- Requested CPU load: %u%% ---\n", load_levels[i]);
        for (unsigned int cpu = 0U; cpu < CORE_COUNT; cpu++) {
            print_one_result(cpu, i, &cores[cpu].results[i]);
        }
    }

    return RT_EOK;
}
