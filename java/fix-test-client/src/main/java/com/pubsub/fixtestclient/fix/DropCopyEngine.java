// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.fix;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import quickfix.ConfigError;
import quickfix.SessionID;
import quickfix.SessionSettings;
import quickfix.SocketInitiator;

/**
 * The drop copy session's QuickFIX/J initiator, started when the client starts and connecting again whenever it is not
 * connected, as a drop copy client is meant to stay connected all day.
 *
 * Each Logon asks for both directions' numbers to start again at 1 (ResetSeqNumFlag). The drop copy service keeps how far
 * through the venue's reports the session has been sent apart from its numbering, so a reset loses nothing: the session
 * is sent every report made since it was last connected, and none twice. Starting again at 1 is what lets this client
 * keep no store of its numbers that could disagree with the service's after either was restarted.
 */
public class DropCopyEngine {

    private static final Logger log = LoggerFactory.getLogger(DropCopyEngine.class);

    private final DropCopySettings settings;
    private final DropCopyApplication application;
    private final String fileLogPath;
    private SocketInitiator initiator;

    /**
     * @param settings    where the session logs on, and as whom
     * @param application the session's application, which hands the copies to the blotter
     * @param fileLogPath the directory QuickFIX/J writes the session's message log in
     */
    public DropCopyEngine(DropCopySettings settings, DropCopyApplication application, String fileLogPath) {
        this.settings = settings;
        this.application = application;
        this.fileLogPath = fileLogPath;
    }

    /** Starts the initiator, which connects and logs on, and connects again after each loss. */
    public synchronized void start() throws ConfigError {
        if (initiator != null) {
            return;
        }
        SessionSettings sessionSettings = buildSettings(settings, fileLogPath);
        initiator = new SocketInitiator(application, new quickfix.MemoryStoreFactory(), sessionSettings,
                new MaskingLogFactory(new quickfix.FileLogFactory(sessionSettings)), new quickfix.DefaultMessageFactory());
        initiator.start();
        log.info("Drop copy session started: {}", settings);
    }

    /** Logs the session out and stops the initiator. */
    public synchronized void stop() {
        if (initiator != null) {
            initiator.stop();
            initiator = null;
        }
    }

    /** @return whether the drop copy session is logged on now */
    public boolean isLoggedOn() {
        return application.isLoggedOn();
    }

    /**
     * The QuickFIX/J settings of the drop copy session.
     *
     * The same dictionaries as the trading session: the venue's own for the application messages, and QuickFIX/J's for
     * the session layer (see FixEngine). Unknown fields are accepted, so that a field the venue adds to its reports
     * later does not end the session.
     */
    static SessionSettings buildSettings(DropCopySettings settings, String fileLogPath) {
        SessionSettings sessionSettings = new SessionSettings();
        sessionSettings.setString("ConnectionType", "initiator");
        sessionSettings.setString("HeartBtInt", "30");
        sessionSettings.setString("SenderCompID", settings.compId());
        sessionSettings.setString("TargetCompID", settings.targetCompId());
        sessionSettings.setString("TransportDataDictionary", "FIXT11.xml");
        sessionSettings.setString("AppDataDictionary", "venue_dictionary/FIX50SP2.xml");
        sessionSettings.setString("DefaultApplVerID", "FIX.5.0SP2");
        sessionSettings.setString("FileLogPath", fileLogPath);
        sessionSettings.setString("ResetOnLogon", "Y");
        sessionSettings.setString("ReconnectInterval", "5");
        sessionSettings.setString("StartTime", "00:00:00");
        sessionSettings.setString("EndTime", "00:00:00");
        sessionSettings.setString("ValidateUserDefinedFields", "N");
        sessionSettings.setString("AllowUnknownMsgFields", "Y");

        SessionID sessionId = new SessionID("FIXT.1.1", settings.compId(), settings.targetCompId());
        sessionSettings.setString(sessionId, "BeginString", "FIXT.1.1");
        sessionSettings.setString(sessionId, "SocketConnectHost", settings.host());
        sessionSettings.setString(sessionId, "SocketConnectPort", String.valueOf(settings.port()));
        return sessionSettings;
    }
}
