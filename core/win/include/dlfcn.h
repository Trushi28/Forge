/* dlopen() through LoadLibrary. Native plugins stay off on Windows (see
   README); this exists so plugin.c builds unchanged. */
#ifndef FORGE_WIN_DLFCN_H
#define FORGE_WIN_DLFCN_H
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#define RTLD_LAZY 1
void *dlopen(const char *path, int flags);
void *dlsym(void *handle, const char *name);
int dlclose(void *handle);
const char *dlerror(void);
#endif
