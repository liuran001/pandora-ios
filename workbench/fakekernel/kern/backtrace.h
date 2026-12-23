/* who asks to leave a network (drivers/board/apple80211.c, apple80211_test.c alone): on the host nobody's frames are looked at */
#include "../fakekernel.h"
struct backtrace_user_info { int btui_error; };
#define BTUINFO_INIT { 0 }
typedef struct vm_shared_region *vm_shared_region_t;
typedef uint64_t mach_vm_offset_t;
typedef void *task_t;
static inline unsigned backtrace_user(uintptr_t *frames, unsigned most, void *control, struct backtrace_user_info *info)
{ (void)frames; (void)most; (void)control; (void)info; return 0; }
static inline vm_shared_region_t vm_shared_region_get(task_t task) { (void)task; return NULL; }
static inline void vm_shared_region_deallocate(vm_shared_region_t region) { (void)region; }
#define proc_best_name(process) "somebody"
#define current_proc() NULL
