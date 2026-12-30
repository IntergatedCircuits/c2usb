// SPDX-License-Identifier: MPL-2.0
// The compiler's calls for atomic read-modify-write on cores without such instructions
// (Cortex-M0/M0+). Zephyr's cpp_atomics.c only has compare_exchange; weak, in case it adds these.
#include <stdint.h>
#include <zephyr/irq.h>
#include <zephyr/toolchain.h>

// NOLINTBEGIN(bugprone-macro-parentheses,bugprone-reserved-identifier)
#define DEFINE_ATOMIC_RMW(name, n, type, operation)                                                \
	__weak type __atomic_##name##_##n(volatile void *ptr, type value, int memorder)            \
	{                                                                                          \
		volatile type *p = ptr;                                                            \
		ARG_UNUSED(memorder);                                                              \
		const unsigned int key = irq_lock();                                               \
		const type previous = *p;                                                          \
		*p = (type)(operation);                                                            \
		irq_unlock(key);                                                                   \
		return previous;                                                                   \
	}

#define DEFINE_ATOMICS(n, type)                                                                    \
	DEFINE_ATOMIC_RMW(exchange, n, type, value)                                                \
	DEFINE_ATOMIC_RMW(fetch_add, n, type, previous + value)                                    \
	DEFINE_ATOMIC_RMW(fetch_sub, n, type, previous - value)                                    \
	DEFINE_ATOMIC_RMW(fetch_and, n, type, previous &value)                                     \
	DEFINE_ATOMIC_RMW(fetch_or, n, type, previous | value)

DEFINE_ATOMICS(1, uint8_t)
DEFINE_ATOMICS(2, uint16_t)
DEFINE_ATOMICS(4, uint32_t)
// NOLINTEND(bugprone-macro-parentheses,bugprone-reserved-identifier)
