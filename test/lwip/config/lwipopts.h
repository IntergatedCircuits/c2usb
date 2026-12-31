/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#ifdef __cplusplus
extern "C"
{
#endif
void sys_lock_tcpip_core(void);
void sys_unlock_tcpip_core(void);
void sys_check_core_locking(void);
void sys_mark_tcpip_thread(void);
#ifdef __cplusplus
}
#endif

#define LWIP_TCPIP_CORE_LOCKING          1
#define LWIP_FREERTOS_CHECK_CORE_LOCKING 1
#define LOCK_TCPIP_CORE()                sys_lock_tcpip_core()
#define UNLOCK_TCPIP_CORE()              sys_unlock_tcpip_core()
#define LWIP_ASSERT_CORE_LOCKED()        sys_check_core_locking()
#define LWIP_MARK_TCPIP_THREAD()         sys_mark_tcpip_thread()

#define SYS_LIGHTWEIGHT_PROT             1
#define MEM_ALIGNMENT                    8
#define MEM_SIZE                         30000
#define PBUF_POOL_SIZE                   16
#define LWIP_NETIF_API                   1
#define LWIP_NETCONN                     0
#define LWIP_SOCKET                      0
#define LWIP_STATS                       0
#define ETHARP_SUPPORT_STATIC_ENTRIES    1
#define TCPIP_MBOX_SIZE                  32
#define TCPIP_THREAD_STACKSIZE           32768
#define TCPIP_THREAD_PRIO                3
