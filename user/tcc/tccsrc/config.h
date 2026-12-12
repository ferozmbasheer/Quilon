/* TinyCC configuration for Quilon (hand-written; replaces ./configure). */
#define TCC_VERSION "0.9.27"
#define CONFIG_TCC_STATIC 1          /* no dlopen */
#define CONFIG_TCCDIR "/tcc"         /* private dir on the Quilon disk: /tcc/include, /tcc/lib */
#define CONFIG_TCC_SYSINCLUDEPATHS "/tcc/include"
#define CONFIG_TCC_LIBPATHS "/tcc/lib"
#define CONFIG_TCC_CRTPREFIX "/tcc/lib"
#define CONFIG_TCC_ELFINTERP "-"     /* never used: output is always static */
#define CONFIG_TCC_PREDEFS 1
#define QUILON_NO_BACKTRACE 1
