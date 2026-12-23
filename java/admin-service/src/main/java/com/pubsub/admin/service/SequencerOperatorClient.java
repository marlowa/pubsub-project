// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.service;

import com.pubsub.admin.protocol.Authentication;
import com.pubsub.admin.protocol.LeaderFollower;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

import javax.net.ssl.KeyManagerFactory;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLParameters;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.TrustManagerFactory;
import java.io.BufferedInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.security.KeyFactory;
import java.security.KeyStore;
import java.security.PrivateKey;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.security.spec.PKCS8EncodedKeySpec;
import java.util.ArrayList;
import java.util.Base64;
import java.util.List;

/**
 * Asks the sequencers, as an operator, to change a firm's share of new orders for the current trading day
 * (docs/availability/the_record_of_commands_never_stops_trading.md, section 5.1).
 *
 * <p>It does what scripts/operator_firm_share.py does: it sends a FirmShareChangeRequest to each sequencer's listener
 * for operators, over TLS, and reads each answer. Only the sequencer that leads acts; the other answers NotLeader. The
 * listener accepts only a client presenting a certificate signed by the operator's certificate authority, so this
 * presents the operator's certificate, and it accepts only a sequencer whose certificate the same authority signed and
 * names the host it was asked for.
 *
 * <p>A connection is made for each request and closed after its answer: a change of share is rare.
 */
public final class SequencerOperatorClient {
    private static final Logger log = LoggerFactory.getLogger(SequencerOperatorClient.class);
    // The key store is held only in memory, so its password protects nothing; Java requires one.
    private static final char[] IN_MEMORY_PASSWORD = "in-memory".toCharArray();

    /** One sequencer's listener for operators. */
    public record Endpoint(String name, String host, int port) {
        @Override
        public String toString() {
            return name + " (" + host + ":" + port + ")";
        }
    }

    /**
     * What the sequencers answered.
     *
     * @param changed     whether the sequencer that leads changed the share
     * @param explanation each sequencer's answer, or why it could not be asked, one line each
     */
    public record Result(boolean changed, String explanation) {}

    private final List<Endpoint> endpoints;
    private final SSLContext tls;
    private final int timeoutMillis;

    /**
     * @param endpoints     each sequencer's listener for operators
     * @param certificate   the operator's certificate, PEM
     * @param privateKey    its private key, PEM, PKCS #8
     * @param authority     the operator's certificate authority, PEM, which signed the sequencers' certificates
     * @param timeoutMillis how long to wait for each sequencer
     */
    public SequencerOperatorClient(List<Endpoint> endpoints, Path certificate, Path privateKey, Path authority, int timeoutMillis)
            throws IOException, GeneralSecurityException {
        this.endpoints = List.copyOf(endpoints);
        this.tls = operatorTls(certificate, privateKey, authority);
        this.timeoutMillis = timeoutMillis;
    }

    /**
     * Asks every sequencer to change the share of {@code firmId} for {@code tradingDay} to {@code share}.
     *
     * @param tradingDay   the trading day, YYYYMMDD, which must be the one the sequencers' WAL holds
     * @param firmId       the firm
     * @param share        its new share; positive
     * @param reason       why, which the WAL records with the change
     * @param operatorName who asks, which the WAL records with the change
     * @return whether the sequencer that leads changed it, and every answer in words
     */
    public Result changeFirmShare(int tradingDay, String firmId, long share, String reason, String operatorName) {
        LeaderFollower.FirmShareChangeRequest request = new LeaderFollower.FirmShareChangeRequest();
        request.trading_day = tradingDay;
        request.firm_id = firmId;
        request.new_share = share;
        request.reason = reason;
        request.operator_name = operatorName;
        ByteBuffer encoded = ByteBuffer.allocate(LeaderFollower.FirmShareChangeRequest.encodedSize(request));
        LeaderFollower.FirmShareChangeRequest.encode(request, encoded);
        byte[] payload = encoded.array();

        boolean changed = false;
        List<String> lines = new ArrayList<>();
        for (Endpoint endpoint : endpoints) {
            try {
                LeaderFollower.FirmShareChangeAnswer answer = ask(endpoint, payload);
                lines.add(endpoint.name() + ": " + answer.outcome + " -- " + answer.explanation);
                if (LeaderFollower.FirmShareChangeOutcome.Changed.equals(answer.outcome)) {
                    changed = true;
                }
            } catch (IOException e) {
                lines.add(endpoint.name() + ": could not be asked -- " + e.getMessage());
            }
        }
        String explanation = String.join("\n", lines);
        log.warn("changeFirmShare: operator {} asked for firm {}'s share on trading day {} to be {} ({}): {}", operatorName, firmId, tradingDay, share,
                reason, explanation.replace('\n', ';'));
        return new Result(changed, explanation);
    }

    private LeaderFollower.FirmShareChangeAnswer ask(Endpoint endpoint, byte[] payload) throws IOException {
        Socket plain = new Socket();
        plain.connect(new InetSocketAddress(endpoint.host(), endpoint.port()), timeoutMillis);
        try (SSLSocket socket = (SSLSocket) tls.getSocketFactory().createSocket(plain, endpoint.host(), endpoint.port(), true)) {
            socket.setSoTimeout(timeoutMillis);
            SSLParameters parameters = socket.getSSLParameters();
            // The sequencer's certificate must name the host asked for, as the Python tools require.
            parameters.setEndpointIdentificationAlgorithm("HTTPS");
            socket.setSSLParameters(parameters);
            socket.startHandshake();
            OutputStream out = socket.getOutputStream();
            ByteBuffer header = ByteBuffer.allocate(Authentication.PDU_HEADER_SIZE);
            Authentication.writeHeader(header, LeaderFollower.FirmShareChangeRequest.PDU_ID, payload.length);
            out.write(header.array());
            out.write(payload);
            out.flush();
            DataInputStream in = new DataInputStream(new BufferedInputStream(socket.getInputStream()));
            while (true) {
                byte[] headerBytes = new byte[Authentication.PDU_HEADER_SIZE];
                in.readFully(headerBytes);
                int[] decoded = Authentication.readHeader(ByteBuffer.wrap(headerBytes));
                byte[] body = new byte[decoded[1]];
                in.readFully(body);
                // Anything else the listener sends first is passed over, as the Python tools do.
                if (decoded[0] == LeaderFollower.FirmShareChangeAnswer.PDU_ID) {
                    LeaderFollower.FirmShareChangeAnswer answer = LeaderFollower.FirmShareChangeAnswer.decode(ByteBuffer.wrap(body));
                    if (answer == null) {
                        throw new IOException("its FirmShareChangeAnswer could not be decoded");
                    }
                    return answer;
                }
            }
        } catch (IOException e) {
            plain.close();
            throw e;
        }
    }

    /**
     * A TLS context that presents the operator's certificate and trusts only the operator's certificate authority.
     */
    public static SSLContext operatorTls(Path certificate, Path privateKey, Path authority) throws IOException, GeneralSecurityException {
        CertificateFactory certificates = CertificateFactory.getInstance("X.509");
        Certificate[] chain;
        try (InputStream in = Files.newInputStream(certificate)) {
            chain = certificates.generateCertificates(in).toArray(new Certificate[0]);
        }
        Certificate authorityCertificate;
        try (InputStream in = Files.newInputStream(authority)) {
            authorityCertificate = certificates.generateCertificate(in);
        }
        KeyStore keys = KeyStore.getInstance("PKCS12");
        keys.load(null, null);
        keys.setKeyEntry("operator", readPrivateKey(privateKey), IN_MEMORY_PASSWORD, chain);
        KeyManagerFactory keyManagers = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
        keyManagers.init(keys, IN_MEMORY_PASSWORD);
        KeyStore trusted = KeyStore.getInstance("PKCS12");
        trusted.load(null, null);
        trusted.setCertificateEntry("operator-certificate-authority", authorityCertificate);
        TrustManagerFactory trustManagers = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        trustManagers.init(trusted);
        SSLContext context = SSLContext.getInstance("TLS");
        context.init(keyManagers.getKeyManagers(), trustManagers.getTrustManagers(), null);
        return context;
    }

    /** A private key in PEM, PKCS #8 ("BEGIN PRIVATE KEY"), RSA or elliptic curve. */
    static PrivateKey readPrivateKey(Path path) throws IOException, GeneralSecurityException {
        String pem = Files.readString(path, StandardCharsets.US_ASCII);
        int begin = pem.indexOf("-----BEGIN PRIVATE KEY-----");
        int end = pem.indexOf("-----END PRIVATE KEY-----");
        if (begin < 0 || end < begin) {
            throw new GeneralSecurityException(path + " does not hold a PKCS #8 private key (-----BEGIN PRIVATE KEY-----)");
        }
        String body = pem.substring(begin + "-----BEGIN PRIVATE KEY-----".length(), end).replaceAll("\\s", "");
        PKCS8EncodedKeySpec specification = new PKCS8EncodedKeySpec(Base64.getDecoder().decode(body));
        try {
            return KeyFactory.getInstance("RSA").generatePrivate(specification);
        } catch (GeneralSecurityException notRsa) {
            return KeyFactory.getInstance("EC").generatePrivate(specification);
        }
    }
}
