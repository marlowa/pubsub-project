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
import static org.junit.jupiter.api.Assertions.assertSame;
import static org.junit.jupiter.api.Assertions.assertTrue;

class DropCopyApplicationTest {

    private static final SessionID SESSION = new SessionID("FIXT.1.1", "DROPCOPY1", "GATEWAY");

    private static Message ofType(String msgType) {
        Message message = new Message();
        message.getHeader().setString(MsgType.FIELD, msgType);
        return message;
    }

    @Test
    void theLogonCarriesThePassword() throws FieldNotFound {
        DropCopyApplication application = new DropCopyApplication("secret", message -> { });
        Message logon = ofType(MsgType.LOGON);
        application.toAdmin(logon, SESSION);
        assertEquals("secret", logon.getString(Password.FIELD));
    }

    @Test
    void noOtherMessageCarriesThePassword() {
        DropCopyApplication application = new DropCopyApplication("secret", message -> { });
        Message heartbeat = ofType(MsgType.HEARTBEAT);
        application.toAdmin(heartbeat, SESSION);
        assertFalse(heartbeat.isSetField(Password.FIELD));
    }

    @Test
    void everyApplicationMessageGoesToTheBlotter() {
        List<Message> copies = new ArrayList<>();
        DropCopyApplication application = new DropCopyApplication("secret", copies::add);
        Message report = ofType(MsgType.EXECUTION_REPORT);
        application.fromApp(report, SESSION);
        application.toApp(ofType(MsgType.EXECUTION_REPORT), SESSION);
        assertEquals(1, copies.size());
        assertSame(report, copies.get(0));
    }

    @Test
    void logonAndLogoutAreTracked() {
        DropCopyApplication application = new DropCopyApplication("secret", message -> { });
        application.onCreate(SESSION);
        assertFalse(application.isLoggedOn());
        application.onLogon(SESSION);
        assertTrue(application.isLoggedOn());

        Message logout = ofType(MsgType.LOGOUT);
        logout.setString(Text.FIELD, "comp id not configured");
        application.fromAdmin(logout, SESSION);
        application.onLogout(SESSION);
        assertFalse(application.isLoggedOn());
        assertEquals("comp id not configured", application.lastLogoutReason());
    }

    @Test
    void theSettingsResetTheNumbersOnEachLogonAndNameTheService() throws ConfigError, quickfix.FieldConvertError {
        DropCopySettings settings = new DropCopySettings("localhost", 9895, "DROPCOPY1", "secret", "GATEWAY");
        SessionSettings sessionSettings = DropCopyEngine.buildSettings(settings, "output");
        assertEquals("Y", sessionSettings.getString(SESSION, "ResetOnLogon"));
        assertEquals("localhost", sessionSettings.getString(SESSION, "SocketConnectHost"));
        assertEquals(9895L, sessionSettings.getLong(SESSION, "SocketConnectPort"));
    }

    @Test
    void theEngineStartsAndStopsWithNoServiceListening() throws ConfigError {
        // Nothing listens on port 1, so the initiator only tries to connect; starting and stopping must still work, and
        // the session is not logged on.
        DropCopySettings settings = new DropCopySettings("127.0.0.1", 1, "DROPCOPY1", "secret", "GATEWAY");
        DropCopyEngine engine = new DropCopyEngine(settings, new DropCopyApplication("secret", message -> { }),
                System.getProperty("java.io.tmpdir"));
        engine.start();
        engine.start();
        assertFalse(engine.isLoggedOn());
        engine.stop();
        engine.stop();
    }
}
