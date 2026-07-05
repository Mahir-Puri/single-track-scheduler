# Design Document

## 1. Threads

I'm using N+1 threads, where N is the number of trains listed in the
input file (N train threads plus the main thread).

- One thread per train (N threads total). Each train thread represents one
  train going through its whole life cycle:
    1. Sleep for loading_time * 100ms (usleep), since loading time is given
       in tenths of a second.
    2. Print the "is ready to go" line once loading is done.
    3. Join the correct ready queue and wait until the scheduling rules say
       it's this train's turn AND the main track is free.
    4. Once it's allowed on, print the "is ON the main track" line, sleep
       for crossing_time * 100ms, then print the "is OFF the main track"
       line.
    5. Update the shared scheduling info (last direction, back-to-back
       count, track free again) and exit the thread.

- The main thread does the setup and teardown: reads the input file, builds
  an array of train structs (direction, priority, loading time, crossing
  time, train number = its line number starting at 0), sets up the mutexes
  and the condition variable, opens output.txt, creates all the train
  threads with pthread_create, and then waits for all of them with
  pthread_join. After all joins return it closes the file, destroys the
  mutex/convar, and exits.

## 2. Independent threads vs. a controller thread

I decided not to use a separate controller thread. All the train threads
are basically doing the same logic and they coordinate through one shared
chunk of "scheduler state" (the 4 ready queues, whether the track is busy,
the last direction that crossed, and the back-to-back counter), protected by
a mutex.

When a train finishes loading, it adds itself to the right queue and then
checks: "given the current state, am I the one who should go next, and is
the track free?" If yes, it takes the track itself. If no, it waits on the
condition variable until something changes (track frees up, or a new train
joins a queue) and checks again.

This way every train thread is sort of "self-scheduling" - whichever thread
wakes up and sees that the rules pick it, takes the track. Adding a whole
extra controller thread just to make that same decision would be more
complicated for no real benefit, since the check is just a small function
that reads shared state under the mutex anyway. So the simpler design wins:
no controller thread.

## 3. Mutexes

There are 2 mutexes:

- `sched_mutex`: protects all the scheduling state. This includes the 4 ready
  queues (high-priority East, high-priority West, low-priority East,
  low-priority West), the track_busy flag (is a train currently crossing),
  last_direction (direction of the last train that crossed), and
  consecutive_count (how many trains in a row crossed in last_direction). Any
  time a train thread wants to add itself to a queue, remove itself from a
  queue, check if it's its turn, or update last_direction/consecutive_count
  after crossing, it has to hold sched_mutex.

- `output_mutex`: protects writing to output.txt and computing the simulation
  timestamp (elapsed time since the program started). Since multiple train
  threads can finish loading or finish crossing at roughly the same real
  time, this ensures two threads don't interleave their printf lines or
  grab slightly different "current times" in a way that looks inconsistent
  in the output. So every print of a "ready"/"ON"/"OFF" line is wrapped:
  lock output_mutex, get elapsed time, fprintf to output.txt, unlock
  output_mutex.

Two mutexes is enough here - everything that's shared either falls under
"scheduling decision state" or "output/timestamp", so this covers it
without overcomplicating things.

## 4. Is the main thread idle?

Mostly yes. The main thread does real work only at the very start (reading
the input file, filling in the train array, initializing the mutexes/convar,
opening the output file, and calling pthread_create N times) and at the very
end (closing the file, destroying the mutex/convar, freeing memory).

In between, the main thread is just sitting in a loop of pthread_join calls,
one per train thread, which blocks until that particular thread has exited.
So for almost the entire runtime of the simulation, the main thread isn't
doing any actual scheduling work - it's just blocked waiting for the worker
(train) threads to finish. All the real "scheduling decisions" happen inside
the train threads themselves.

## 5. Representing stations (queues of loaded trains ready to depart)

There are 4 separate queues, one for each combination of priority and
direction:
  - HE: high-priority trains heading East
  - HW: high-priority trains heading West
  - LE: low-priority trains heading East
  - LW: low-priority trains heading West

Each queue is just a fixed-size array of train numbers (size N is a safe
upper bound since there are at most N trains total) plus a counter for how
many slots are currently filled. An array is used instead of a linked list
mainly because N is known up front (after reading the input file) and N is
small, so a simple array with insertion is plenty fast and easier to get
right than managing malloc'd list nodes.

Each queue is kept sorted by (loading_time, train_number), smallest first.
When a train finishes loading and grabs sched_mutex, it inserts itself into
the correct queue at the right sorted position (basically an insertion-sort
style insert). That way queue[0] is always "the train in this bucket that
should go first if this bucket is chosen" - which matches the rule "earliest
loading time first, and if tied, whichever appeared first in the input
file" (train_number breaks ties, and train_number also corresponds to input
order).

Sorting by loading_time/train_number is preferred over "whoever grabs the
mutex first goes first in the queue", because two threads could finish
their usleep() at almost the same real time and the OS might wake them in a
slightly different order than their loading times would suggest. Sorting by
the actual loading_time value (which is known from the input file, not from
real-world timing) makes the ordering deterministic.

## 6. Avoiding concurrent modification of shared data

Every piece of shared state has exactly one mutex that "owns" it:

- The 4 queue arrays, track_busy, last_direction, and consecutive_count are
  only ever read or written while holding sched_mutex. No thread touches any
  of these without locking sched_mutex first and unlocking it right after.

- output.txt and the timestamp calculation are only touched while holding
  output_mutex.

Basically, before touching anything shared, the matching mutex gets locked,
the read/modify/write happens, then it's unlocked. Critical sections are
kept short (just array/int updates or a single fprintf) so threads aren't
stuck waiting on each other for long. This is the standard mutual exclusion
pattern: shared data + multiple threads means every access needs a lock
around it, otherwise you get race conditions (e.g., two trains both
thinking the track is free and both starting to cross).

## 7. Condition variables

There is 1 condition variable: `track_cond`.

- Condition it represents: "something about the scheduling state changed
  that might mean it's now my turn to cross." This covers two events: (a)
  the train that was crossing just finished and set track_busy = false, or
  (b) a new train just got added to one of the 4 queues (which could matter
  if the track was free but nobody was ready yet). After either event, the
  thread broadcasts track_cond so everyone waiting re-checks.

- Associated mutex: sched_mutex.

- Why that mutex: the thing each waiting train needs to check - "is the
  track free AND does the scheduling rule pick me?" - depends entirely on
  data protected by sched_mutex (the queues, track_busy, last_direction,
  consecutive_count). pthread_cond_wait() has to be called while holding the
  mutex that protects the condition it's waiting on, so that "check the
  condition" and "go to sleep if it's false" happen atomically (otherwise
  you could miss a wakeup that happens between the check and the wait).

- What happens after pthread_cond_wait() unblocks and re-acquires the
  mutex: the thread is still inside a while loop, so it just re-runs the
  check - "is track_busy == false AND am I the train the scheduling function
  picks?" If yes, it breaks out of the loop, removes itself from its queue,
  sets track_busy = true, updates last_direction and consecutive_count, then
  unlocks sched_mutex and goes on to cross the track. If no (the wakeup
  wasn't for this thread, or someone else got picked instead), it just calls
  pthread_cond_wait() again and goes back to sleep. This while-loop-around-
  cond_wait pattern is the normal way to handle the fact that broadcast wakes
  up everyone, not just the "right" thread, and also covers spurious
  wakeups.

## 8. Overall algorithm

**Main thread:**
  - Open the input file, read each line into a Train struct (direction,
    loading_time, crossing_time), train_number = its position in the file
    starting at 0.
  - Initialize sched_mutex, output_mutex, track_cond.
  - Initialize shared state: all 4 queues empty, track_busy = false,
    last_direction = NONE, consecutive_count = 0.
  - Record the simulation start time (gettimeofday) so every thread can
    compute elapsed time for the timestamps.
  - Open output.txt for writing.
  - For each train, pthread_create() a thread running train_thread(&trains[i]).
  - For each train thread, pthread_join().
  - Close output.txt, destroy sched_mutex/output_mutex/track_cond, free
    memory, exit.

**Train thread (for train i):**
  1. usleep(loading_time * 100000) : this is the loading delay.
  2. Lock output_mutex, compute elapsed time, print
     "Train %2d is ready to go %4s", unlock output_mutex.
  3. Lock sched_mutex.
  4. Insert train i into the correct queue (based on its priority/direction)
     in sorted order by (loading_time, train_number).
  5. pthread_cond_broadcast(&track_cond) : let everyone re-check, in case
     the track is free and nobody else was ready before.
  6. while ( !(track_busy == false && pick_next() == i) )
         pthread_cond_wait(&track_cond, &sched_mutex);
  7. Train i was picked: remove i from its queue, set track_busy = true,
     update last_direction/consecutive_count for direction of train i.
  8. Unlock sched_mutex.
  9. Lock output_mutex, print "Train %2d is ON the main track going %4s",
     unlock output_mutex.
  10. usleep(crossing_time * 100000) : this is the crossing delay.
  11. Lock output_mutex, print "Train %2d is OFF the main track after going
      %4s", unlock output_mutex.
  12. Lock sched_mutex, set track_busy = false, pthread_cond_broadcast(&track_cond),
      unlock sched_mutex.
  13. pthread_exit().

`pick_next()` is a helper function, only ever called while holding
sched_mutex, that just reads state and returns a train number (or -1 if
nobody can go):

  - First check starvation: if consecutive_count >= 2 and the direction
    opposite to last_direction has at least one train waiting (in either its
    high or low queue), then that opposite direction MUST get the next slot.
    Pick the high-priority queue for that direction if non-empty, otherwise
    the low-priority queue, and return the front (queue[0]) of whichever one
    is non-empty.

  - Otherwise, normal rules:
      - If HE or HW is non-empty (high priority beats low priority):
          - If both HE and HW are non-empty, pick the direction opposite to
            last_direction (if last_direction == NONE, i.e. nothing has
            crossed yet, pick West / HW).
          - If only one of HE/HW is non-empty, pick that one.
          - Return queue[0] of the chosen queue.
      - Else if LE or LW is non-empty, do the exact same logic with the
        low-priority queues.
      - Else return -1 (no train is ready yet, track stays idle until the
        next broadcast).

  After a train is picked and actually takes the track (step 7 above), if
  its direction == last_direction, consecutive_count++, otherwise
  last_direction = its direction and consecutive_count = 1.

This whole thing is really just a small priority-scheduling policy
(high priority first, FIFO-by-loading-time within a priority/direction, and
an anti-starvation override) implemented with a shared mutex for mutual
exclusion and a condition variable so waiting threads block instead of
busy-waiting/spinning on the lock - same idea as a ready queue + scheduler in
an OS, just simulated with pthreads. The main track is the single shared
resource that only one thread (train) can hold at a time.
