/* <dirent.h> for MSVC, over FindFirstFile (see win_posix.c). */
#ifndef FORGE_MSVC_DIRENT_H
#define FORGE_MSVC_DIRENT_H
typedef forge_win_DIR DIR;
#define dirent forge_win_dirent
#define opendir forge_win_opendir
#define readdir forge_win_readdir
#define closedir forge_win_closedir
#endif
