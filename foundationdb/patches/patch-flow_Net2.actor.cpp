$NetBSD$

illumos: do not lose TLS records on a short write.

SSLConnection::write() uses Boost's synchronous ssl::stream::write_some()
on a non-blocking socket. When the kernel takes only part of a record's
ciphertext and refuses the rest, Boost drops the remainder; the data is
then sent again as a new record and the peer fails the connection with
"bad record mac". illumos applies a write in chunks of 10 x MSS and
reports POLLOUT only when the socket is not flow-controlled, so cap each
TLS write at 8 KiB, write only after a zero-timeout poll() reports
POLLOUT, and fail the connection, with a trace event, if a write is
still refused. A workaround for this kernel, not a general fix.

--- flow/Net2.actor.cpp.orig	2026-12-10 00:00:00.000000000 +0000
+++ flow/Net2.actor.cpp
@@ -43,6 +43,10 @@
 #include <boost/date_time/posix_time/posix_time_types.hpp>
 #include <boost/range.hpp>
 #include <boost/algorithm/string/join.hpp>
+#ifdef __illumos__
+#include <cerrno>
+#include <poll.h>
+#endif
 #include "flow/network.h"
 #include "flow/IThreadPool.h"
 
@@ -1230,6 +1234,12 @@
 		// broken pipe error.
 		limit = std::min(limit, 2016);
 #endif
+#ifdef __illumos__
+		// See illumosTlsWriteReady().
+		limit = std::min(limit, illumosTlsWriteLimit);
+		if (!illumosTlsWriteReady())
+			return 0;
+#endif
 		boost::system::error_code err;
 		++g_net2->countWrites;
 
@@ -1248,6 +1258,21 @@
 				}
 			ASSERT(notEmpty);
 
+#ifdef __illumos__
+			if (err == boost::asio::error::would_block) {
+				// The socket was writable, so a would-block now means the kernel refused ciphertext that Boost had
+				// already taken from OpenSSL. Sending the same data again would encrypt it as a new record and the
+				// peer would fail the connection ("bad record mac"), so fail it here, visibly. sent says nothing
+				// either way: Boost can drop ciphertext and still return 0.
+				TraceEvent(SevWarnAlways, "N2_TLSRecordLost", id)
+				    .detail("PeerAddr", peer_address)
+				    .detail("PeerAddress", peer_address)
+				    .detail("Sent", sent)
+				    .detail("Limit", limit);
+				closeSocket();
+				throw connection_failed();
+			}
+#endif
 			if (err == boost::asio::error::would_block) {
 				++g_net2->countWouldBlock;
 				return 0;
@@ -1261,6 +1286,45 @@
 		return sent;
 	}
 
+#ifdef __illumos__
+	// A TLS write goes through Boost's synchronous ssl::stream::write_some() on a non-blocking socket. Boost takes a
+	// record's ciphertext out of OpenSSL and, if the socket takes only part of it and then refuses the rest, drops the
+	// remainder. illumos applies a write in chunks of _maxpsz_multiplier x MSS (10 x 1448 = 14480 bytes by default),
+	// checks flow control only before each chunk, and reports POLLOUT exactly when the socket is not flow-controlled,
+	// which only this connection's own writes change. So a record that fits in one chunk, written while POLLOUT holds,
+	// is taken whole: cap the data at 8192 bytes (8214 bytes on the wire with TLS 1.3, 8221 with TLS 1.2) and write only
+	// after a zero-timeout poll reports POLLOUT. A smaller chunk (an MSS under 823 bytes at the default multiplier, or a
+	// multiplier under 6 at MSS 1448) fails the connection in write() rather than corrupting the stream. A workaround
+	// for this kernel, not a general fix: that would keep refused ciphertext and send it before encrypting more.
+	static constexpr int illumosTlsWriteLimit = 8192;
+
+	// True: write now (the socket is writable, or has an error or hang-up the write will report). False: not writable,
+	// so write() returns 0 and the caller waits on onWritable(). A failed poll fails the connection: nothing is
+	// encrypted without a readiness answer.
+	bool illumosTlsWriteReady() {
+		struct pollfd pfd;
+		pfd.fd = socket.native_handle();
+		pfd.events = POLLOUT;
+		pfd.revents = 0;
+		int n;
+		do {
+			n = ::poll(&pfd, 1, 0);
+		} while (n < 0 && errno == EINTR);
+		if (n == 0)
+			return false;
+		if (n < 0) {
+			int e = errno;
+			TraceEvent(SevWarnAlways, "N2_TLSWriteGateError", id)
+			    .detail("PeerAddr", peer_address)
+			    .detail("PeerAddress", peer_address)
+			    .detail("Errno", e);
+			closeSocket();
+			throw connection_failed();
+		}
+		return true;
+	}
+#endif
+
 	NetworkAddress getPeerAddress() const override { return peer_address; }
 
 	bool hasTrustedPeer() const override { return has_trusted_peer; }
