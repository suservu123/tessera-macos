#pragma once

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void tessera_rmdir_recursive(const char *path) {
  DIR *d = opendir(path);
  if (!d) {
    unlink(path);
    return;
  }
  struct dirent *de;
  char child[PATH_MAX];
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
    if (n <= 0 || (size_t)n >= sizeof(child)) continue;
    struct stat st;
    if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) tessera_rmdir_recursive(child);
    else unlink(child);
  }
  closedir(d);
  rmdir(path);
}

static inline void tessera_cleanup_metal_archive_usage_db_once(void) {
  const char *env = getenv("D3D12MTL_ARCHIVE_DB_CLEANUP");
  if (env && env[0] == '0') return;
  char cache_dir[PATH_MAX];
  size_t len = confstr(_CS_DARWIN_USER_CACHE_DIR, cache_dir, sizeof(cache_dir));
  if (len == 0 || len >= sizeof(cache_dir)) return;
  while (len > 1 && cache_dir[len - 1] == '/') cache_dir[--len] = '\0';

  char metal_dir[PATH_MAX];
  if (snprintf(metal_dir, sizeof(metal_dir), "%s/com.apple.metal", cache_dir) >= (int)sizeof(metal_dir)) return;
  mkdir(metal_dir, 0755);

  char lock_path[PATH_MAX];
  if (snprintf(lock_path, sizeof(lock_path), "%s/.tessera_archive_lock", metal_dir) >= (int)sizeof(lock_path)) return;
  int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
  if (fd < 0) return;

  if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
    char db_dir[PATH_MAX], data_mdb[PATH_MAX];
    if (snprintf(db_dir, sizeof(db_dir), "%s/archiveUsage.db", metal_dir) < (int)sizeof(db_dir) &&
        snprintf(data_mdb, sizeof(data_mdb), "%s/data.mdb", db_dir) < (int)sizeof(data_mdb)) {
      struct stat st;
      if (stat(data_mdb, &st) == 0 && st.st_size >= 768 * 1024) {
        tessera_rmdir_recursive(db_dir);
      }
    }

    const time_t now = time(NULL);
    char archiver_dir[PATH_MAX], wine_archiver_dir[PATH_MAX];
    const int has_arch = snprintf(archiver_dir, sizeof(archiver_dir), "%s/com.apple.gpuarchiver", cache_dir) < (int)sizeof(archiver_dir);
    const int has_wine_arch = snprintf(wine_archiver_dir, sizeof(wine_archiver_dir),
                                       "%s/com.redshot.proton.wine/com.apple.gpuarchiver", cache_dir) < (int)sizeof(wine_archiver_dir);
    const char *dirs[4] = {
        metal_dir,
        cache_dir,
        has_arch ? archiver_dir : NULL,
        has_wine_arch ? wine_archiver_dir : NULL,
    };
    const time_t max_ages[4] = {3600, 3600, 60, 60};
    for (int i = 0; i < 4; i++) {
      if (!dirs[i]) continue;
      DIR *d = opendir(dirs[i]);
      if (!d) continue;
      struct dirent *de;
      char p[PATH_MAX];
      while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "gpuarchiver-", 12) != 0) continue;
        if (snprintf(p, sizeof(p), "%s/%s", dirs[i], de->d_name) >= (int)sizeof(p)) continue;
        struct stat st;
        if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode) && now - st.st_mtime > max_ages[i]) {
          tessera_rmdir_recursive(p);
        }
      }
      closedir(d);
    }
  }

  (void)flock(fd, LOCK_SH);
}

static inline void tessera_cleanup_metal_archive_usage_db(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, tessera_cleanup_metal_archive_usage_db_once);
}

#ifdef __cplusplus
}
#endif
