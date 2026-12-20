/* Resource limits apply to sandboxed workers, which do not run on Windows. */
#ifndef FORGE_WIN_SYS_RESOURCE_H
#define FORGE_WIN_SYS_RESOURCE_H
typedef unsigned long long rlim_t;
struct rlimit { rlim_t rlim_cur, rlim_max; };
#define RLIMIT_CPU 0
#define RLIMIT_AS 1
#define RLIMIT_NOFILE 2
#define RLIMIT_CORE 3
#define RLIM_INFINITY (~0ULL)
static inline int setrlimit(int r, const struct rlimit *l) { (void)r; (void)l; return 0; }
static inline int getrlimit(int r, struct rlimit *l) { (void)r; l->rlim_cur = l->rlim_max = RLIM_INFINITY; return 0; }
#endif
