// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import org.apache.avro.AvroRuntimeException;
import org.apache.avro.Schema;

import java.io.IOException;
import java.io.InputStream;
import java.net.URI;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.security.KeyStore;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.time.Duration;
import java.util.Base64;
import java.util.HashMap;
import java.util.Map;
import javax.net.ssl.SSLContext;
import javax.net.ssl.TrustManagerFactory;

/**
 * Asks the schema registry for schemas, through the interface Confluent defined. Java checks that the registry's certificate was signed
 * by the configured authority and names the host in the address, before the password is sent. Each schema is asked for once.
 */
public final class RegistryClient implements WriterSchemas {

    private static final Duration TIME_LIMIT = Duration.ofSeconds(10);
    private static final int OK = 200;
    private static final int NOT_FOUND = 404;

    private final CheckerConfiguration.Registry registry;
    private final HttpClient client;
    private final Map<Integer, Schema> schemas = new HashMap<>();

    public RegistryClient(CheckerConfiguration.Registry registry) throws IOException, GeneralSecurityException {
        this.registry = registry;
        this.client = HttpClient.newBuilder().sslContext(trusting(Path.of(registry.trustedCertificatesFile()))).connectTimeout(TIME_LIMIT).build();
    }

    @Override
    public Schema schemaNumbered(int number) throws IOException, UndecodableEventException {
        final Schema known = schemas.get(number);
        if (known != null) {
            return known;
        }
        final HttpResponse<String> answer = ask("/schemas/ids/" + number);
        if (answer.statusCode() == NOT_FOUND) {
            throw new UndecodableEventException("the schema registry holds no schema with number " + number);
        }
        if (answer.statusCode() != OK) {
            throw new IOException("the schema registry answered with HTTP status " + answer.statusCode());
        }
        try {
            final JsonNode body = new ObjectMapper().readTree(answer.body());
            final Schema schema = new Schema.Parser().parse(body.path("schema").asText());
            schemas.put(number, schema);
            return schema;
        } catch (final JsonProcessingException | AvroRuntimeException exception) {
            throw new IOException("the schema registry's answer for number " + number + " could not be understood", exception);
        }
    }

    private HttpResponse<String> ask(String path) throws IOException {
        final String login = registry.username() + ":" + registry.password();
        final HttpRequest request = HttpRequest.newBuilder(URI.create(registry.url() + path)).timeout(TIME_LIMIT)
                .header("Authorization", "Basic " + Base64.getEncoder().encodeToString(login.getBytes(StandardCharsets.UTF_8))).build();
        try {
            return client.send(request, HttpResponse.BodyHandlers.ofString());
        } catch (final InterruptedException exception) {
            Thread.currentThread().interrupt();
            throw new IOException("interrupted while asking the schema registry", exception);
        }
    }

    private static SSLContext trusting(Path certificates) throws IOException, GeneralSecurityException {
        final KeyStore trusted = KeyStore.getInstance(KeyStore.getDefaultType());
        trusted.load(null, null);
        try (InputStream file = Files.newInputStream(certificates)) {
            int count = 0;
            for (final Certificate certificate : CertificateFactory.getInstance("X.509").generateCertificates(file)) {
                trusted.setCertificateEntry("authority" + count++, certificate);
            }
        }
        final TrustManagerFactory managers = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        managers.init(trusted);
        final SSLContext context = SSLContext.getInstance("TLS");
        context.init(null, managers.getTrustManagers(), null);
        return context;
    }
}
