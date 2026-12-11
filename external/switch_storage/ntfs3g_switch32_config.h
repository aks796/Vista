/* Generated configuration header for libntfs-3g 2022.10.3 on 32-bit Nintendo Switch
 * (devkitARM arm-none-eabi + libnx32). Derived from devkitPro's switch-ntfs-3g
 * package (Rhys Koedijk, DarkMatterCore). */

#ifndef _NTFS3G_SWITCH32_CONFIG_H_
#define _NTFS3G_SWITCH32_CONFIG_H_

#define DISABLE_PLUGINS 1
#define HAVE_ATEXIT 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_CTYPE_H 1
#define HAVE_DUP2 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_FFS 1
#define HAVE_GETOPT_H 1
#define HAVE_GETOPT_LONG 1
#define HAVE_GETTIMEOFDAY 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIBGEN_H 1
#define HAVE_LIMITS_H 1
#define HAVE_LOCALE_H 1
#define HAVE_MACHINE_ENDIAN_H 1
#define HAVE_MALLOC_H 1
#define HAVE_MBRTOWC 1
#define HAVE_MBSINIT 1
#define HAVE_MEMCPY 1
#define HAVE_MEMMOVE 1
#define HAVE_MEMSET 1
#define HAVE_PWD_H 1
#define HAVE_RANDOM 1
#define HAVE_REALPATH 1
#define HAVE_REGEX_H 1
#define HAVE_SETLOCALE 1
#define HAVE_SNPRINTF 1
#define HAVE_STAT_EMPTY_STRING_BUG 1
#define HAVE_STDARG_H 1
#define HAVE_STDDEF_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRCASECMP 1
#define HAVE_STRCHR 1
#define HAVE_STRDUP 1
#define HAVE_STRERROR 1
#define HAVE_STRFTIME 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_STRNLEN 1
#define HAVE_STRSEP 1
#define HAVE_STRTOL 1
#define HAVE_STRTOUL 1
#define HAVE_STRUCT_STAT_ST_ATIM 1
#define HAVE_STRUCT_STAT_ST_BLOCKS 1
#define HAVE_STRUCT_STAT_ST_RDEV 1
#define HAVE_ST_BLOCKS 1
#define HAVE_SYSCONF 1
#define HAVE_SYS_ENDIAN_H 1
#define HAVE_SYS_IOCTL_H 1
#define HAVE_SYS_PARAM_H 1
#define HAVE_SYS_STATVFS_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_TIME_H 1
#define HAVE_UNISTD_H 1
#define HAVE_UTIME 1
#define HAVE_UTIME_H 1
#define HAVE_UTIME_NULL 1
#define HAVE_VPRINTF 1
#define HAVE_WCHAR_H 1
#define HAVE__BOOL 1
#define MAJOR_IN_MKDEV 1
#define NO_NTFS_DEVICE_DEFAULT_IO_OPS 1
#define PACKAGE "ntfs-3g"
#define PACKAGE_BUGREPORT "ntfs-3g-devel@lists.sf.net"
#define PACKAGE_NAME "ntfs-3g"
#define PACKAGE_STRING "ntfs-3g 2022.10.3"
#define PACKAGE_TARNAME "ntfs-3g"
#define PACKAGE_URL ""
#define PACKAGE_VERSION "2022.10.3"
#define STDC_HEADERS 1
#define VERSION "2022.10.3"
#define WORDS_LITTLEENDIAN 1

/* devkitARM/newlib's <sys/mkdev.h> provides mkdev/major/minor rather than makedev. */
#include <sys/mkdev.h>
#ifndef makedev
#define makedev(maj, min) mkdev((maj), (min))
#endif

#endif /* _NTFS3G_SWITCH32_CONFIG_H_ */
