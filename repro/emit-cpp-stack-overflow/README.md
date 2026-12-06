# C++ emit stack overflow reproducer

A module with a long chain of dependent additions makes `pycircuit-emit --target cpp`
recurse once per chain link. With the default 8 MiB stack the tool receives SIGSEGV
(exit status 139) and the driver reports an empty rejection.

```
$ PYC_TOOLCHAIN_ROOT=<install> ./run.sh 1500
generated chain.py with 1500 dependent additions
--- emit with default stack limit
8192
default stack exit status: 139
--- emit with 512 MiB stack
big stack exit status: 0
big stack output bytes: 855354
```

Observed thresholds on the reported candidate (8 MiB stack): 1200 chain links succeed,
1500 segfault. Raising the stack to 512 MiB makes 1500 and larger chains succeed.

`gen_chain.py [depth]` writes `chain.py`; `run.sh [depth] [workdir]` compiles, links and
runs the C++ emit twice.
