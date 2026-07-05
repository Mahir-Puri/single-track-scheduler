#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <ctype.h>
#include <time.h>

/*
 * mts - single-track train scheduler
 * Each train is its own thread (N threads + main = N+1 total).
 * Threads share global data (queues, track state) since they all live
 * in the same process, which is exactly why access to it needs to be
 * guarded by mutexes.
 */

#define MAX_TRAINS 100

#define EAST 0
#define WEST 1
#define HIGH 0
#define LOW 1

// indices into queues[]
#define HE 0
#define HW 1
#define LE 2
#define LW 3

typedef struct
{
    int num;
    int dir;
    int priority;
    int loading_time;
    int crossing_time;
} Train;

typedef struct
{
    int items[MAX_TRAINS];
    int count;
} Queue;

// global train list - shared across all threads (lecture 7 slide 6: threads share data)
int num_trains = 0;
Train trains[MAX_TRAINS];

// 4 ready queues, one per (priority, direction) combo
Queue queues[4];

/*
 * Scheduling state - all of this is shared and needs to be protected.
 * Lecture 9 slide 3 showed the counter example: two threads reading
 * and writing the same variable without locking = non-deterministic result.
 * Same problem here if two trains both read track_busy = 0 and both try
 * to cross at once. So everything below is only touched under sched_mutex.
 */
int track_busy = 0;
int last_dir = -1; // -1 = nothing has crossed yet
int consec = 0;    // how many in a row in last_dir

/*
 * Two mutexes as described in my design doc:
 * - sched_mutex: guards all scheduling state (queues, track_busy, etc.)
 * - out_mutex: guards writes to output.txt so lines don't interleave
 *
 * Lecture 9 slide 9 said to "choose the right (size of) critical section"
 * so I tried to keep these locked only for the minimum needed.
 *
 * Using PTHREAD_MUTEX_INITIALIZER (lecture 9 slide 22: pthread_mutex_init)
 * since these are global - static init is fine here.
 */
pthread_mutex_t sched_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t out_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * One condition variable: track_cond, paired with sched_mutex.
 * Lecture 9 slide 24: "condition variable used together with mutex"
 * - mutex controls access to shared data
 * - cond variable lets threads block until the condition they care about changes
 */
pthread_cond_t track_cond = PTHREAD_COND_INITIALIZER;

struct timespec start_time;
FILE *outfile;

/* compute elapsed time since start as HH:MM:SS.tenths */
void get_elapsed(int *hh, int *mm, int *ss, int *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long ms = (now.tv_sec - start_time.tv_sec) * 1000 + (now.tv_nsec - start_time.tv_nsec) / 1000000;
    int tenths = (int)(ms / 100);
    *t = tenths % 10;
    int secs = tenths / 10;
    *ss = secs % 60;
    int mins = secs / 60;
    *mm = mins % 60;
    *hh = mins / 60;
}

/* sorted insert into queue q by (loading_time, train_num) ascending
 * Keeping the queue sorted means queue[0] is always the right train
 * to send next from that bucket - no need to search at pick time. */
void queue_insert(int q, int train_num)
{
    int i = queues[q].count;
    while (i > 0)
    {
        int prev = queues[q].items[i - 1];
        if (trains[prev].loading_time > trains[train_num].loading_time ||
            (trains[prev].loading_time == trains[train_num].loading_time && prev > train_num))
        {
            queues[q].items[i] = queues[q].items[i - 1];
            i--;
        }
        else
        {
            break;
        }
    }
    queues[q].items[i] = train_num;
    queues[q].count++;
}

/* remove the front element of queue q */
void queue_pop(int q)
{
    for (int i = 0; i < queues[q].count - 1; i++)
        queues[q].items[i] = queues[q].items[i + 1];
    queues[q].count--;
}

/*
 * pick_next - returns the train number that should cross next, or -1.
 * Must be called while holding sched_mutex (it reads shared queue state).
 *
 * This is basically the scheduling policy from the spec:
 *   1. Anti-starvation override (2 in a row same dir -> force opposite)
 *   2. High priority beats low priority
 *   3. Tie on direction: pick opposite of last, West if nothing has crossed yet
 */
int pick_next(void)
{
    // anti-starvation: after 2 in a row same dir, force opposite direction
    if (consec >= 2 && last_dir != -1)
    {
        int oh;
        int ol;
        if (last_dir == EAST)
        {
            oh = HW;
            ol = LW;
        }
        else
        {
            oh = HE;
            ol = LE;
        }
        if (queues[oh].count > 0)
            return queues[oh].items[0];
        if (queues[ol].count > 0)
            return queues[ol].items[0];
        // no trains waiting the other way, fall through to normal rules
    }

    // high priority beats low (lecture 9 slide 7: critical section = one thread at a time,
    // here we pick which one based on priority rules from the spec)
    int he = queues[HE].count > 0;
    int hw = queues[HW].count > 0;
    if (he || hw)
    {
        if (he && hw)
        {
            // both directions ready: pick opposite of last, West if none crossed
            if (last_dir == EAST)
                return queues[HW].items[0];
            if (last_dir == WEST)
                return queues[HE].items[0];
            return queues[HW].items[0]; // last_dir == -1: West wins per spec
        }
        if (he)
            return queues[HE].items[0];
        else
            return queues[HW].items[0];
    }

    int le = queues[LE].count > 0;
    int lw = queues[LW].count > 0;
    if (le || lw)
    {
        if (le && lw)
        {
            if (last_dir == EAST)
                return queues[LW].items[0];
            if (last_dir == WEST)
                return queues[LE].items[0];
            return queues[LW].items[0]; // West wins
        }
        if (le)
            return queues[LE].items[0];
        else
            return queues[LW].items[0];
    }

    return -1; // nobody ready yet
}

/*
 * train_thread - one of these runs per train (lecture 7 slide 19:
 * pthread_create sets PC to start_routine(arguments), which is here).
 *
 * Life cycle of a train thread:
 *   1. sleep for loading time (simulate loading)
 *   2. print ready, join the right queue
 *   3. wait until it's our turn AND track is free
 *   4. cross, print ON/OFF
 *   5. release track, wake others, exit
 */
void *train_thread(void *arg)
{
    int num = *(int *)arg;
    Train *tr = &trains[num];
    const char *dir_str;
    if (tr->dir == EAST)
        dir_str = "East";
    else
        dir_str = "West";
    int hh, mm, ss, t;

    // loading phase - times are in tenths of a second so multiply by 100000 for usleep
    usleep(tr->loading_time * 100000);

    /*
     * Print "ready" - lock out_mutex first so two threads that finish
     * loading at the same time don't scramble their output lines.
     * This is the critical section pattern from lecture 9 slide 10:
     * Lock() before accessing shared resource, Unlock() after.
     */
    pthread_mutex_lock(&out_mutex);
    get_elapsed(&hh, &mm, &ss, &t);
    fprintf(outfile, "%02d:%02d:%02d.%d Train %2d is ready to go %4s\n",
            hh, mm, ss, t, num, dir_str);
    fflush(outfile);
    pthread_mutex_unlock(&out_mutex);

    // figure out which queue this train belongs to
    int qi;
    if (tr->priority == HIGH && tr->dir == EAST)
        qi = HE;
    else if (tr->priority == HIGH && tr->dir == WEST)
        qi = HW;
    else if (tr->priority == LOW && tr->dir == EAST)
        qi = LE;
    else
        qi = LW;

    /*
     * Grab sched_mutex, insert into queue, then wait.
     *
     * The wait loop pattern (lecture 9 slide 24-25):
     *   lock mutex -> check condition -> if false, cond_wait -> recheck -> ...
     *
     * I use while() not if() because:
     *   - broadcast wakes ALL waiting threads, not just the one that should go
     *   - spurious wakeups can happen (man page mentions this)
     * So after waking up we re-run pick_next() to confirm it's actually our turn.
     */
    pthread_mutex_lock(&sched_mutex);
    queue_insert(qi, num);

    // broadcast in case the track was idle and nobody was in queue before us
    pthread_cond_broadcast(&track_cond);

    while (track_busy || pick_next() != num)
        pthread_cond_wait(&track_cond, &sched_mutex);
    // pthread_cond_wait atomically releases sched_mutex and blocks,
    // then re-acquires it before returning (lecture 9 slide 24)

    // it's our turn - take the track
    queue_pop(qi);
    track_busy = 1;
    if (tr->dir == last_dir)
    {
        consec++;
    }
    else
    {
        last_dir = tr->dir;
        consec = 1;
    }
    pthread_mutex_unlock(&sched_mutex);

    // print ON - again using out_mutex so output doesn't interleave
    pthread_mutex_lock(&out_mutex);
    get_elapsed(&hh, &mm, &ss, &t);
    fprintf(outfile, "%02d:%02d:%02d.%d Train %2d is ON the main track going %4s\n",
            hh, mm, ss, t, num, dir_str);
    fflush(outfile);
    pthread_mutex_unlock(&out_mutex);

    // crossing - simulate time on the track
    usleep(tr->crossing_time * 100000);

    // print OFF
    pthread_mutex_lock(&out_mutex);
    get_elapsed(&hh, &mm, &ss, &t);
    fprintf(outfile, "%02d:%02d:%02d.%d Train %2d is OFF the main track after going %4s\n",
            hh, mm, ss, t, num, dir_str);
    fflush(outfile);
    pthread_mutex_unlock(&out_mutex);

    /*
     * Release the track and wake up all waiting trains.
     * Using broadcast not signal (lecture 9 slide 24) because multiple
     * trains could be waiting and we don't know which one pick_next()
     * will choose - signal would only wake one, which might be the wrong one.
     */
    pthread_mutex_lock(&sched_mutex);
    track_busy = 0;
    pthread_cond_broadcast(&track_cond);
    pthread_mutex_unlock(&sched_mutex);

    // lecture 7 slide 19: pthread_exit to terminate a created thread
    pthread_exit(NULL);
}

int main(int argc, char *argv[])
{
    if (argc != 2)
    {
        fprintf(stderr, "Usage: %s <input_file>\n", argv[0]);
        return 1;
    }

    FILE *in = fopen(argv[1], "r");
    if (!in)
    {
        perror("fopen input");
        return 1;
    }

    // read each line: direction char, loading time, crossing time
    // uppercase = high priority (E/W), lowercase = low priority (e/w)
    char dc;
    int lt, ct;
    while (fscanf(in, " %c %d %d", &dc, &lt, &ct) == 3)
    {
        trains[num_trains].num = num_trains;
        if (tolower(dc) == 'e')
            trains[num_trains].dir = EAST;
        else
            trains[num_trains].dir = WEST;

        if (isupper(dc))
            trains[num_trains].priority = HIGH;
        else
            trains[num_trains].priority = LOW;
        trains[num_trains].loading_time = lt;
        trains[num_trains].crossing_time = ct;
        num_trains++;
    }
    fclose(in);

    for (int i = 0; i < 4; i++)
        queues[i].count = 0;

    outfile = fopen("output.txt", "w");
    if (!outfile)
    {
        perror("fopen output.txt");
        return 1;
    }

    // record start time so every thread can compute elapsed time the same way
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    /*
     * Create one thread per train (lecture 7 slide 19: pthread_create).
     * This is the same pattern as the producer-consumer example from
     * lecture 7 slide 23, just with N threads instead of 2.
     * Pass &args[i] so each thread gets its own train number without
     * any of them sharing the same pointer (common bug with loop variable).
     */
    pthread_t tids[MAX_TRAINS];
    int args[MAX_TRAINS];
    for (int i = 0; i < num_trains; i++)
    {
        args[i] = i;
        pthread_create(&tids[i], NULL, train_thread, &args[i]);
    }

    /*
     * Wait for all train threads to finish (lecture 7 slide 20: pthread_join
     * "waits for target thread to exit and releases its resources").
     * Main thread just blocks here until everyone is done - it has no
     * scheduling work to do itself.
     */
    for (int i = 0; i < num_trains; i++)
        pthread_join(tids[i], NULL);

    fclose(outfile);

    // cleanup - lecture 9 slide 21: "destroy the mutex variable" at the end
    pthread_mutex_destroy(&sched_mutex);
    pthread_mutex_destroy(&out_mutex);
    pthread_cond_destroy(&track_cond);

    return 0;
}
