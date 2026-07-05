# Single-Track Scheduler (mts)

A multi-threaded simulation of trains sharing a single-track section, written in C with pthreads.

Each train runs as its own thread and self-schedules access to the shared track through a small priority-based policy:

- Reads trains from an input file (direction, loading time, crossing time)
- Spawns one thread per train plus the main thread (N+1 total)
- Uses two mutexes (`sched_mutex` for scheduling state, `out_mutex` for output)
- Uses one condition variable (`track_cond`) to block trains waiting for the track
- Implements priority scheduling with anti-starvation (after 2 consecutive same-direction crossings, the opposite direction gets priority)
- Writes all output to `output.txt` in a fixed timestamped format

See [DESIGN.md](DESIGN.md) for the full design write-up (threading model, synchronization, and scheduling algorithm).

## Build and Run

```
make
./mts input.txt
```

Output is saved to `output.txt`.

## Test Input

The included `input.txt` is a small example (3 trains: low-E, high-W, high-E).

Expected execution time: approximately 2.6 seconds.

## Notes

- Loading and crossing times are in tenths of a second (`usleep(time * 100000)`)
- Timestamps in output are elapsed real time since program start (`CLOCK_MONOTONIC`)
- Queues are sorted by (loading_time, train_number) so ordering is deterministic
