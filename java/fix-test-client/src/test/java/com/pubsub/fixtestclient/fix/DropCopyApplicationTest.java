// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.fix;

import org.junit.jupiter.api.Test;
import quickfix.ConfigError;
import quickfix.FieldNotFound;
import quickfix.Message;
import quickfix.SessionID;
import quickfix.SessionSettings;
import quickfix.field.MsgType;
import quickfix.field.Password;
import quickfix.field.Text;

import java.util.ArrayList;
import java.util.List;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertSame;
import static org.junit.jupiter.api.Assertions.assertTrue;

class DropCopyApplicationTest {

    private static final SessionID SESSION = new SessionID("FIXT.1.1", "DROPCOPY1", "GATEWAY");

    private static Message ofType(String msgType) {
        Message message = new Message();
        message.getHeader().setString(MsgType.FIELD, msgType);
        return message;
    }

    private static DropCopyApplication preparedWith(String password) {
        DropCopyApplication application = new DropCopyApplication(message -> { });
        application.prepareLogon(password);
        return application;
    }

    @Test
    void theLogonCarriesThePassword() throws FieldNotFound {
        DropCopyApplication application = preparedWith("secret");
        Message logon = ofType(MsgType.LOGON);
        application.toAdmin(logon, SESSION);
        assertEquals("secret", logon.getString(Password.FIELD));
    }

    @Test
    void noOtherMessageCarriesThePassword() {
        DropCopyApplication application = preparedWith("secret");
        Message heartbeat = ofType(MsgType.HEARTBEAT);
        application.toAdmin(heartbeat, SESSION);
        assertFalse(heartbeat.isSetField(Password.FIELD));
    }

    @Test
    void everyApplicationMessageGoesToTheBlotter() {
        List<Message> copies = new ArrayList<>();
        DropCopyApplication application = new DropCopyApplication(copies::add);
        Message report = ofType(MsgType.EXECUTION_REPORT);
        application.fromApp(report, SESSION);
        application.toApp(ofType(MsgType.EXECUTION_REPORT), SESSION);
        assertEquals(1, copies.size());
        assertSame(report, copies.get(0));
    }

    @Test
    void aForgottenPasswordIsNotSent() {
        DropCopyApplication application = preparedWith("secret");
        application.forgetPassword();
        Message logon = ofType(MsgType.LOGON);
        application.toAdmin(logon, SESSION);
        assertFalse(logon.isSetField(Password.FIELD));
    }

    @Test
    void logonAndLogoutAreTracked() {
        DropCopyApplication application = preparedWith("secret");
        application.onCreate(SESSION);
        assertFalse(application.isLoggedOn());
        assertNull(application.logonTime());
        application.onLogon(SESSION);
        assertTrue(application.isLoggedOn());
        assertNotNull(application.logonTime());

        Message logout = ofType(MsgType.LOGOUT);
        logout.setString(Text.FIELD, "comp id not configured");
        application.fromAdmin(logout, SESSION);
        application.onLogout(SESSION);
        assertFalse(application.isLoggedOn());
        assertNull(application.logonTime());
        assertEquals("comp id not configured", application.lastLogoutReason());

        // The next logon starts with no reason left over from this one.
        application.prepareLogon("secret");
        assertEquals("", application.lastLogoutReason());
    }

    @Test
    void theSettingsResetTheNumbersOnEachLogonAndNameTheService() throws ConfigError, quickfix.FieldConvertError {
        DropCopySettings settings = new DropCopySettings("localhost", 9895, "DROPCOPY1", "secret", "GATEWAY");
        SessionSettings sessionSettings = DropCopyEngine.buildSettings(settings, "output");
        assertEquals("Y", sessionSettings.getString(SESSION, "ResetOnLogon"));
        assertEquals("localhost", sessionSettings.getString(SESSION, "SocketConnectHost"));
        assertEquals(9895L, sessionSettings.getLong(SESSION, "SocketConnectPort"));
    }

    // Nothing listens on port 1, so in these tests the initiator only tries to connect, and what the service would do is
    // played by calling the application directly.
    private static final DropCopySettings NOWHERE = new DropCopySettings("127.0.0.1", 1, "DROPCOPY1", "secret", "GATEWAY");

    @Test
    void aLogonIsUnderWayUntilTheServiceAnswersAndEndsOnLogout() {
        DropCopyEngine engine = new DropCopyEngine(new DropCopyApplication(message -> { }), System.getProperty("java.io.tmpdir"));
        assertEquals("", engine.logon(NOWHERE));
        SessionStatus status = engine.getStatus();
        assertTrue(status.loggingOn());
        assertFalse(status.loggedOn());
        assertEquals("DROPCOPY1", status.senderCompId());
        assertEquals(1, status.port());

        engine.logout();
        status = engine.getStatus();
        assertFalse(status.loggingOn());
        assertFalse(status.loggedOn());
        assertEquals("", status.lastError());
    }

    @Test
    void aRefusedLogonEndsTheAttemptWithTheServicesReason() {
        DropCopyApplication application = new DropCopyApplication(message -> { });
        DropCopyEngine engine = new DropCopyEngine(application, System.getProperty("java.io.tmpdir"));
        engine.logon(NOWHERE);
        Message logout = ofType(MsgType.LOGOUT);
        logout.setString(Text.FIELD, "comp id not configured");
        application.fromAdmin(logout, SESSION);

        SessionStatus status = engine.getStatus();
        assertFalse(status.loggingOn());
        assertEquals("The drop copy service refused the logon: comp id not configured", status.lastError());
        // The attempt is over, so asking again gives the same answer rather than trying again.
        assertEquals(status.lastError(), engine.getStatus().lastError());
    }

    @Test
    void aSessionThatWasLoggedOnAndIsLostEndsWithAReason() {
        DropCopyApplication application = new DropCopyApplication(message -> { });
        DropCopyEngine engine = new DropCopyEngine(application, System.getProperty("java.io.tmpdir"));
        engine.logon(NOWHERE);
        application.onLogon(SESSION);
        assertTrue(engine.getStatus().loggedOn());
        assertTrue(engine.isLoggedOn());

        application.onLogout(SESSION);
        SessionStatus status = engine.getStatus();
        assertFalse(status.loggedOn());
        assertFalse(status.loggingOn());
        assertEquals("The connection to the drop copy service was lost", status.lastError());
    }
}
