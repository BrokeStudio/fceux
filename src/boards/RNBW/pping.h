#ifndef PPING_H
#define PPING_H

/* Portable Ping, pinging made easy
 *
 * PPing is a C library allowing to make ping requests. It aims at being
 * and avoid requiring non-necessary privileges. As such, you can use the same
 * simple interface on Linux, Windows and OSX without requiring root or
 * administrator permissions.
 *
 * It also comes without dependencies outside of standard system libraries,
 * no include path, nor library to install.
 *
 * Include pping.h and compile pping.cpp separately.
 *
 * Author: Sylvain Gadrat
 * Updated by Antoine GOHIN / 2026-12-21
 * License: WTFPL v2
 */

#ifdef __cplusplus
extern "C" {
#endif

	struct pping_s;

	/* Resolve addr and prepare ICMP. Returns NULL on failure.
	 * If supplied, bad_host is set to 1 for an empty or unresolved host, 0 otherwise.
	 */
	struct pping_s* pping_init(const char* addr, int* bad_host);

	/* Send one request. Returns 0 on success, 1 on error, 2 on timeout. */
	int pping_ping(struct pping_s* pping);
	void pping_free(struct pping_s* pping);

#ifdef __cplusplus
}
#endif

#endif
