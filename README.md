# CS370-Term-Project-2026
This will be our repo for our CS370 Term Project


## Running

Build with `make`, then start the whole system from the repo root with one command:

```
./build/bin/supervisor --backend=fake
```

The supervisor starts `hub`, then `light_proc` and `soil_proc`, and logs `CHILD_STARTED name=<name> pid=<pid>` for each. `--backend=fake` uses synthetic readings; it is needed until the real sensor backend is implemented, since the default (`real`) sensors exit at once.

To see all 4 processes, with the supervisor as the parent (PPID) of the other three, run this in a second terminal:

```
ps -o pid,ppid,args -p $(pgrep -x supervisor) --ppid $(pgrep -x supervisor)
```

Stop everything with Ctrl-C, or `kill $(pgrep -x supervisor)`.
