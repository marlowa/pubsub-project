// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.service;

import com.pubsub.admin.model.SessionSettings;
import com.pubsub.admin.model.ThrottleLimits;
import com.pubsub.admin.protocol.Authentication;
import org.junit.jupiter.api.AfterEach;
import org.junit.jupiter.api.Test;

import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLServerSocket;
import javax.net.ssl.SSLSocket;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.URISyntaxException;
import java.nio.ByteBuffer;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.security.cert.X509Certificate;
import java.util.List;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

/**
 * AuthServiceClient against a stand-in for an authentication service's listener for administration, over TLS with a
 * client certificate required, as the service's is (BUG-0343). Whoever reaches that listener can set any member's
 * password, so the client must present the operator's certificate, and must refuse a service whose certificate the
 * operator's certificate authority did not sign or which names another host.
 */
class AuthServiceClientTest {
    private final ExecutorService listenerThread = Executors.newSingleThreadExecutor();

    /** What the stand-in saw of one connection: the request it read and the subject of the client's certificate. */
    private record Seen(Authentication.SetCredentialRequest request, String clientSubject) {
    }

    @AfterEach
    void stop() {
        listenerThread.shutdownNow();
    }

    private static Path resource(String name) throws URISyntaxException {
        return Paths.get(AuthServiceClientTest.class.getResource("/auth_admin_tls/" + name).toURI());
    }

    // A listener presenting certificate, which requires a client certificate signed by the test's authority.
    private SSLServerSocket listener(String certificate) throws Exception {
        SSLContext tls = SequencerOperatorClient.operatorTls(resource(certificate), resource("service.key"), resource("authority.crt"));
        SSLServerSocket server = (SSLServerSocket) tls.getServerSocketFactory().createServerSocket(0, 1, InetAddress.getLoopbackAddress());
        server.setNeedClientAuth(true);
        return server;
    }

    // Accepts one connection, reads one SetCredentialRequest and answers Success.
    private Future<Seen> answerOnce(SSLServerSocket server) {
        return listenerThread.submit(() -> {
            try (SSLSocket connection = (SSLSocket) server.accept()) {
                connection.startHandshake();
                X509Certificate client = (X509Certificate) connection.getSession().getPeerCertificates()[0];
                DataInputStream in = new DataInputStream(connection.getInputStream());
                byte[] header = new byte[Authentication.PDU_HEADER_SIZE];
                in.readFully(header);
                int[] decoded = Authentication.readHeader(ByteBuffer.wrap(header));
                byte[] body = new byte[decoded[1]];
                in.readFully(body);
                assertEquals(Authentication.SetCredentialRequest.PDU_ID, decoded[0]);
                Authentication.SetCredentialRequest request = Authentication.SetCredentialRequest.decode(ByteBuffer.wrap(body));
                Authentication.SetCredentialResult result = new Authentication.SetCredentialResult();
                result.request_id = request.request_id;
                result.comp_id = request.comp_id;
                result.outcome = Authentication.SetCredentialOutcome.Success;
                ByteBuffer payload = ByteBuffer.allocate(Authentication.SetCredentialResult.encodedSize(result));
                Authentication.SetCredentialResult.encode(result, payload);
                ByteBuffer resultHeader = ByteBuffer.allocate(Authentication.PDU_HEADER_SIZE);
                Authentication.writeHeader(resultHeader, Authentication.SetCredentialResult.PDU_ID, payload.capacity());
                OutputStream out = connection.getOutputStream();
                out.write(resultHeader.array());
                out.write(payload.array());
                out.flush();
                return new Seen(request, client.getSubjectX500Principal().getName());
            }
        });
    }

    /** A comp id's session settings in which each value differs from what an unset field would decode as. */
    private static final SessionSettings SETTINGS = new SessionSettings(true, 45, new ThrottleLimits(100, 50, 200), List.of("order", "drop_copy"));

    private AuthServiceClient client(int port, String certificate, String key) throws Exception {
        SSLContext tls = SequencerOperatorClient.operatorTls(resource(certificate), resource(key), resource("authority.crt"));
        return new AuthServiceClient(List.of(new AuthServiceClient.Endpoint("127.0.0.1", port)), tls);
    }

    @Test
    void thePasswordReachesTheServiceAndTheOperatorsCertificateIsPresented() throws Exception {
        try (SSLServerSocket server = listener("service.crt")) {
            Future<Seen> seen = answerOnce(server);
            client(server.getLocalPort(), "operator.crt", "operator.key").setCredential("MEMBER1", "a password", 4096, SETTINGS);
            Seen what = seen.get(10, TimeUnit.SECONDS);
            assertEquals("MEMBER1", what.request().comp_id);
            assertEquals("a password", what.request().password);
            assertEquals("CN=operator", what.clientSubject());
        }
    }

    @Test
    void theSessionSettingsGoWithThePassword() throws Exception {
        try (SSLServerSocket server = listener("service.crt")) {
            Future<Seen> seen = answerOnce(server);
            client(server.getLocalPort(), "operator.crt", "operator.key").setCredential("MEMBER1", "a password", 4096, SETTINGS);
            Authentication.SetCredentialRequest request = seen.get(10, TimeUnit.SECONDS).request();
            assertTrue(request.cancel_on_disconnect_enabled);
            assertTrue(request.has_cancel_on_disconnect_grace_period_seconds);
            assertEquals(45, request.cancel_on_disconnect_grace_period_seconds);
            assertEquals(100, request.max_place_per_second);
            assertEquals(50, request.max_amend_per_second);
            assertEquals(200, request.max_cancel_per_second);
            assertArrayEquals(new String[] {"order", "drop_copy"}, request.gateway_types);
        }
    }

    @Test
    void aCompIdWithNoGracePeriodOfItsOwnIsSentNone() throws Exception {
        try (SSLServerSocket server = listener("service.crt")) {
            Future<Seen> seen = answerOnce(server);
            SessionSettings noGracePeriod = new SessionSettings(false, null, ThrottleLimits.NONE, List.of("order"));
            client(server.getLocalPort(), "operator.crt", "operator.key").setCredential("MEMBER1", "a password", 4096, noGracePeriod);
            Authentication.SetCredentialRequest request = seen.get(10, TimeUnit.SECONDS).request();
            assertFalse(request.cancel_on_disconnect_enabled);
            assertFalse(request.has_cancel_on_disconnect_grace_period_seconds);
        }
    }

    @Test
    void aServiceWhoseCertificateNamesAnotherHostIsRefused() throws Exception {
        try (SSLServerSocket server = listener("service_named_elsewhere.crt")) {
            Future<Seen> seen = answerOnce(server);
            AuthServiceClient client = client(server.getLocalPort(), "operator.crt", "operator.key");
            IOException refused = assertThrows(IOException.class, () -> client.setCredential("MEMBER1", "a password", 4096, SETTINGS));
            assertTrue(refused.getMessage().contains("127.0.0.1"), refused.getMessage());
            assertThrows(ExecutionException.class, () -> seen.get(10, TimeUnit.SECONDS),
                    "the password must not be sent to a service whose certificate names elsewhere.example");
        }
    }

    @Test
    void aServiceTheAuthorityDidNotSignIsRefused() throws Exception {
        SSLContext strangerTls = SequencerOperatorClient.operatorTls(resource("stranger.crt"), resource("stranger.key"), resource("authority.crt"));
        try (SSLServerSocket server = (SSLServerSocket) strangerTls.getServerSocketFactory().createServerSocket(0, 1, InetAddress.getLoopbackAddress())) {
            Future<Seen> seen = answerOnce(server);
            AuthServiceClient client = client(server.getLocalPort(), "operator.crt", "operator.key");
            assertThrows(IOException.class, () -> client.setCredential("MEMBER1", "a password", 4096, SETTINGS));
            assertThrows(ExecutionException.class, () -> seen.get(10, TimeUnit.SECONDS),
                    "the password must not be sent to a service whose certificate the operator's authority did not sign");
        }
    }

    @Test
    void aClientPresentingACertificateTheAuthorityDidNotSignIsRefusedByTheService() throws Exception {
        try (SSLServerSocket server = listener("service.crt")) {
            Future<Seen> seen = answerOnce(server);
            AuthServiceClient client = client(server.getLocalPort(), "stranger.crt", "stranger.key");
            assertThrows(IOException.class, () -> client.setCredential("MEMBER1", "a password", 4096, SETTINGS));
            assertThrows(ExecutionException.class, () -> seen.get(10, TimeUnit.SECONDS));
        }
    }
}
