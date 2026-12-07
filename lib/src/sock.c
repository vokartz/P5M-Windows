// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/sock.h>
#include <fcntl.h>
#include <errno.h>

CHIAKI_EXPORT ChiakiErrorCode chiaki_socket_set_nonblock(chiaki_socket_t sock, bool nonblock)
{
#ifdef _WIN32
	u_long nbio = nonblock ? 1 : 0;
	if(ioctlsocket(sock, FIONBIO, &nbio) != NO_ERROR)
		return CHIAKI_ERR_UNKNOWN;
#else
	int flags = fcntl(sock, F_GETFL, 0);
	if(flags == -1)
		return CHIAKI_ERR_UNKNOWN;
	flags = nonblock ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
	if(fcntl(sock, F_SETFL, flags) == -1)
		return CHIAKI_ERR_UNKNOWN;
#endif
	return CHIAKI_ERR_SUCCESS;
}

CHIAKI_EXPORT void chiaki_socket_udp_ignore_icmp(chiaki_socket_t sock)
{
#ifdef _WIN32
	if(CHIAKI_SOCKET_IS_INVALID(sock))
		return;
	// SIO_UDP_CONNRESET = _WSAIOW(IOC_VENDOR, 12), SIO_UDP_NETRESET = _WSAIOW(IOC_VENDOR, 15)
	const DWORD ioctls[2] = { 0x9800000C, 0x9800000F };
	for(int i = 0; i < 2; i++)
	{
		BOOL off = FALSE;
		DWORD ret = 0;
		WSAIoctl(sock, ioctls[i], &off, sizeof(off), NULL, 0, &ret, NULL, NULL);
	}
#else
	(void)sock;
#endif
}

CHIAKI_EXPORT bool chiaki_socket_error_is_fatal(void)
{
	// P5M: the errors after which a socket is of no use any more. Everything else a UDP
	// recv reports (an ICMP report, a dropped datagram, the network away for a moment)
	// passes, and ending the stream for it is the only thing that makes it permanent.
#ifdef _WIN32
	int e = WSAGetLastError();
	return e == WSAENOTSOCK || e == WSAEBADF || e == WSAEINVAL || e == WSAEFAULT
		|| e == WSANOTINITIALISED || e == WSAESHUTDOWN || e == WSAEINTR;
#else
	return errno == EBADF || errno == ENOTSOCK || errno == EINVAL || errno == EFAULT;
#endif
}

CHIAKI_EXPORT bool chiaki_socket_udp_error_is_icmp(void)
{
#ifdef _WIN32
	int e = WSAGetLastError();
	return e == WSAECONNRESET || e == WSAENETRESET;
#else
	return errno == ECONNREFUSED;
#endif
}
