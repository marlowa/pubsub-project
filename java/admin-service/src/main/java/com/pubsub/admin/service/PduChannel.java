// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.service;

import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLParameters;
import javax.net.ssl.SSLSocket;
import java.io.BufferedInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;

/**
 * A single-use TLS connection that sends and receives framed PDUs.
 * Knows nothing about the wire format: header encoding and decoding are
 * delegated to the HeaderWriter and HeaderReader supplied by the caller,
 * which are generated from the DSL framing block.
 *
 * The connection checks who is at the other end: the server's certificate must
 * have been signed by an authority the given TLS context trusts, and must name
 * the host connected to. The context also holds the certificate this end
 * presents, for a server that requires one.
 */
public final class PduChannel implements AutoCloseable {

    @FunctionalInterface
    public interface HeaderWriter {
        void write(ByteBuffer buf, int pduId, int payloadLength);
    }

    @FunctionalInterface
    public interface HeaderReader {
        /** Returns [pduId, payloadLength]. Throws if the canary is wrong. */
        int[] read(ByteBuffer buf) throws IOException;
    }

    private final int headerSize;
    private final HeaderWriter headerWriter;
    private final HeaderReader headerReader;

    private final SSLSocket socket;
    private final DataInputStream in;
    private final OutputStream out;

    /**
     * @param tls the TLS context: the authority trusted to sign the server's
     *            certificate, and the certificate this end presents
     */
    public PduChannel(SSLContext tls, String host, int port, int headerSize,
                      HeaderWriter headerWriter, HeaderReader headerReader)
            throws IOException {
        this.headerSize = headerSize;
        this.headerWriter = headerWriter;
        this.headerReader = headerReader;
        this.socket = connectTls(tls, host, port);
        this.in = new DataInputStream(new BufferedInputStream(socket.getInputStream()));
        this.out = socket.getOutputStream();
    }

    public void send(int pduId, byte[] payload) throws IOException {
        ByteBuffer header = ByteBuffer.allocate(headerSize);
        headerWriter.write(header, pduId, payload.length);
        out.write(header.array());
        out.write(payload);
        out.flush();
    }

    public byte[] receive(int expectedPduId) throws IOException {
        byte[] headerBytes = new byte[headerSize];
        in.readFully(headerBytes);
        int[] decoded = headerReader.read(ByteBuffer.wrap(headerBytes));
        int pduId = decoded[0];
        int payloadLength = decoded[1];
        if (pduId != expectedPduId) {
            throw new IOException("Expected PDU ID " + expectedPduId + ", got " + pduId);
        }
        byte[] payload = new byte[payloadLength];
        in.readFully(payload);
        return payload;
    }

    @Override
    public void close() {
        try {
            socket.close();
        } catch (IOException ignored) {
        }
    }

    private static SSLSocket connectTls(SSLContext tls, String host, int port) throws IOException {
        SSLSocket socket = (SSLSocket) tls.getSocketFactory().createSocket(host, port);
        try {
            SSLParameters parameters = socket.getSSLParameters();
            // The server's certificate must name the host connected to, not merely be signed by the authority (BUG-0343).
            parameters.setEndpointIdentificationAlgorithm("HTTPS");
            socket.setSSLParameters(parameters);
            socket.startHandshake();
            return socket;
        } catch (IOException e) {
            socket.close();
            throw new IOException("TLS connection to " + host + ":" + port + " failed: " + e.getMessage(), e);
        }
    }
}
