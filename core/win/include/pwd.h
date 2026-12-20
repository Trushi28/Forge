/* No password database on Windows; config paths come from %APPDATA%. */
#ifndef FORGE_WIN_PWD_H
#define FORGE_WIN_PWD_H
struct passwd { char *pw_name; char *pw_dir; };
static inline struct passwd *getpwuid(int uid) { (void)uid; return 0; }
#endif
