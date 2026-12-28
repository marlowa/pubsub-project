// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.service;

import com.pubsub.admin.protocol.Authentication;
import com.pubsub.admin.protocol.VenueMessages;
import org.junit.jupiter.api.AfterEach;
import org.junit.jupiter.api.Test;

import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLServerSocket;
import javax.net.ssl.SSLSocket;
import java.io.DataInputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.URISyntaxException;
import java.nio.ByteBuffer;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;

/**
 * SequencerOperatorClient against a stand-in for a sequencer's listener for operators, over TLS with a client
 * certificate required, as the sequencer's is.
 */
class SequencerOperatorClientTest {
    private final ExecutorService listenerThread = Executors.newSingleThreadExecutor();

    @AfterEach
    void stop() {
        listenerThread.shutdownNow();
    }

    private static Path resource(String name) throws URISyntaxException {
        return Paths.get(SequencerOperatorClientTest.class.getResource("/operator_tls/" + name).toURI());
    }

    // A listener that requires a client certificate signed by the test's authority, reads one FirmShareChangeRequest and
    // answers it with outcome, and returns the request it read.
    private SSLServerSocket listener(String certificate, String key) throws Exception {
        SSLContext tls = SequencerOperatorClient.operatorTls(resource(certificate), resource(key), resource("authority.crt"));
        SSLServerSocket server = (SSLServerSocket) tls.getServerSocketFactory().createServerSocket(0, 1, InetAddress.getLoopbackAddress());
        server.setNeedClientAuth(true);
        return server;
    }

    private Future<VenueMessages.FirmShareChangeRequest> answerOnce(SSLServerSocket server, VenueMessages.FirmShareChangeOutcome outcome) {
        return listenerThread.submit(() -> {
            try (SSLSocket connection = (SSLSocket) server.accept()) {
                DataInputStream in = new DataInputStream(connection.getInputStream());
                byte[] header = new byte[Authentication.PDU_HEADER_SIZE];
                in.readFully(header);
                int[] decoded = Authentication.readHeader(ByteBuffer.wrap(header));
                byte[] body = new byte[decoded[1]];
                in.readFully(body);
                assertEquals(VenueMessages.FirmShareChangeRequest.PDU_ID, decoded[0]);
                VenueMessages.FirmShareChangeRequest request = VenueMessages.FirmShareChangeRequest.decode(ByteBuffer.wrap(body));
                VenueMessages.FirmShareChangeAnswer answer = new VenueMessages.FirmShareChangeAnswer();
                answer.outcome = outcome;
                answer.record_seq_no = 42;
                answer.explanation = "as the stand-in answers";
                ByteBuffer payload = ByteBuffer.allocate(VenueMessages.FirmShareChangeAnswer.encodedSize(answer));
                VenueMessages.FirmShareChangeAnswer.encode(answer, payload);
                ByteBuffer answerHeader = ByteBuffer.allocate(Authentication.PDU_HEADER_SIZE);
                Authentication.writeHeader(answerHeader, VenueMessages.FirmShareChangeAnswer.PDU_ID, payload.capacity());
                OutputStream out = connection.getOutputStream();
                out.write(answerHeader.array());
                out.write(payload.array());
                out.flush();
                return request;
            }
        });
    }

    private SequencerOperatorClient client(int port) throws Exception {
        return new SequencerOperatorClient(List.of(new SequencerOperatorClient.Endpoint("sequencer_primary", "127.0.0.1", port)),
                resource("operator.crt"), resource("operator.key"), resource("authority.crt"), 5000);
    }

    @Test
    void theRequestReachesTheSequencerAndItsAnswerIsReported() throws Exception {
        try (SSLServerSocket server = listener("listener.crt", "listener.key")) {
            Future<VenueMessages.FirmShareChangeRequest> read = answerOnce(server, VenueMessages.FirmShareChangeOutcome.Changed);
            SequencerOperatorClient.Result result = client(server.getLocalPort()).changeFirmShare(20_261_129, "CAM", 2_000_000L, "a load test", "alice");
            VenueMessages.FirmShareChangeRequest request = read.get(10, TimeUnit.SECONDS);
            assertEquals(20_261_129, request.trading_day);
            assertEquals("CAM", request.firm_id);
            assertEquals(2_000_000L, request.new_share);
            assertEquals("a load test", request.reason);
            assertEquals("alice", request.operator_name);
            assertTrue(result.changed(), result.explanation());
            assertTrue(result.explanation().contains("sequencer_primary: Changed -- as the stand-in answers"), result.explanation());
        }
    }

    @Test
    void aRefusalIsReportedAsNotChanged() throws Exception {
        try (SSLServerSocket server = listener("listener.crt", "listener.key")) {
            answerOnce(server, VenueMessages.FirmShareChangeOutcome.SharesWouldNotFit);
            SequencerOperatorClient.Result result = client(server.getLocalPort()).changeFirmShare(20_261_129, "CAM", 99_000_000L, "too much", "alice");
            assertFalse(result.changed());
            assertTrue(result.explanation().contains("SharesWouldNotFit"), result.explanation());
        }
    }

    @Test
    void aListenerTheAuthorityDidNotSignIsNotTrusted() throws Exception {
        try (SSLServerSocket server = listener("impostor.crt", "impostor.key")) {
            answerOnce(server, VenueMessages.FirmShareChangeOutcome.Changed);
            SequencerOperatorClient.Result result = client(server.getLocalPort()).changeFirmShare(20_261_129, "CAM", 2_000_000L, "a load test", "alice");
            assertFalse(result.changed(), "a listener whose certificate the operator's authority did not sign must not be believed");
            assertTrue(result.explanation().contains("could not be asked"), result.explanation());
        }
    }

    @Test
    void noSequencerListeningIsReportedAsNotChanged() throws Exception {
        int port;
        try (SSLServerSocket server = listener("listener.crt", "listener.key")) {
            port = server.getLocalPort();
        }
        SequencerOperatorClient.Result result = client(port).changeFirmShare(20_261_129, "CAM", 2_000_000L, "a load test", "alice");
        assertFalse(result.changed());
        assertTrue(result.explanation().contains("sequencer_primary: could not be asked"), result.explanation());
    }
}
