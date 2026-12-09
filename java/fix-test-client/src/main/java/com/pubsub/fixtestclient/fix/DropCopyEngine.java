// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.fix;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import quickfix.ConfigError;
import quickfix.Session;
import quickfix.SessionID;
import quickfix.SessionSettings;
import quickfix.SocketInitiator;

import java.time.Instant;

/**
 * The drop copy session's QuickFIX/J initiator, logged on from the session page to one instance of the venue's drop copy
 * service.
 *
 * The session sends no orders. While it is logged on, the venue sends it a copy of every execution report on the orders
 * of the sessions its configuration names, and DropCopyApplication adds each to the blotter.
 *
 * A logon the service refuses, a connection that does not succeed within ten seconds, and the loss of a session that
 * was logged on each end the attempt, with the reason, rather than leaving QuickFIX/J to try again for ever in the
 * background. The session page then shows the logon form and the reason, and the user may log on again, to either
 * instance: the service sends a session that logs on again every report made since it was last connected.
 *
 * Each Logon asks for both directions' numbers to start again at 1 (ResetSeqNumFlag). The drop copy service keeps how far
 * through the venue's reports the session has been sent apart from its numbering, so a reset loses nothing, and this
 * client keeps no store of its numbers that could disagree with the service's after either was restarted.
 */
public class DropCopyEngine {

    private static final Logger log = LoggerFactory.getLogger(DropCopyEngine.class);

    /** How long a logon may take, from starting the initiator to the service's Logon, before it is given up. */
    private static final int CONNECT_TIMEOUT_SECONDS = 10;

    private final DropCopyApplication application;
    private final String fileLogPath;

    private SocketInitiator initiator;
    private SessionID sessionId;
    private DropCopySettings settings;
    private boolean loggingOn;
    private Instant connectDeadline;
    private String lastError = "";

    /**
     * @param application the session's application, which hands the copies to the blotter
     * @param fileLogPath the directory QuickFIX/J writes the session's message log in
     */
    public DropCopyEngine(DropCopyApplication application, String fileLogPath) {
        this.application = application;
        this.fileLogPath = fileLogPath;
    }

    /**
     * Starts the initiator, which connects to the service and logs on. Ends any session already started.
     *
     * @param logonSettings where the session logs on, and as whom
     * @return an empty string when the attempt has started, or the reason it could not be started
     */
    public synchronized String logon(DropCopySettings logonSettings) {
        stopInitiator();
        application.prepareLogon(logonSettings.password());
        SessionSettings sessionSettings = buildSettings(logonSettings, fileLogPath);
        try {
            initiator = new SocketInitiator(application, new quickfix.MemoryStoreFactory(), sessionSettings,
                    new MaskingLogFactory(new quickfix.FileLogFactory(sessionSettings)), new quickfix.DefaultMessageFactory());
            initiator.start();
        } catch (ConfigError e) {
            stopInitiator();
            application.forgetPassword();
            return "The drop copy session could not be started: " + e.getMessage();
        }
        settings = logonSettings;
        sessionId = initiator.getSessions().isEmpty() ? null : initiator.getSessions().get(0);
        loggingOn = true;
        connectDeadline = Instant.now().plusSeconds(CONNECT_TIMEOUT_SECONDS);
        lastError = "";
        log.info("Drop copy session started: {}", logonSettings);
        return "";
    }

    /** Logs the session out and stops the initiator. */
    public synchronized void logout() {
        stopInitiator();
        lastError = "";
    }

    /** @return whether the drop copy session is logged on now */
    public boolean isLoggedOn() {
        return application.isLoggedOn();
    }

    /**
     * The state of the session, for the session page. Also where an attempt that has failed, and a session that has been
     * lost, are noticed and ended, since the page asks for this every second.
     *
     * @return the session's state
     */
    public synchronized SessionStatus getStatus() {
        if (initiator == null) {
            return SessionStatus.disconnected(lastError);
        }
        if (application.isLoggedOn()) {
            if (loggingOn) {
                loggingOn = false;
                application.forgetPassword();
            }
            return currentStatus();
        }
        if (loggingOn) {
            if (!application.lastLogoutReason().isEmpty()) {
                return endAttempt("The drop copy service refused the logon: " + application.lastLogoutReason());
            }
            if (Instant.now().isAfter(connectDeadline)) {
                return endAttempt("Connection timed out: check the drop copy service's host and port");
            }
            return currentStatus();
        }
        String reason = application.lastLogoutReason();
        return endAttempt(reason.isEmpty() ? "The connection to the drop copy service was lost" : reason);
    }

    private SessionStatus endAttempt(String reason) {
        log.info("Drop copy session ended: {}", reason);
        stopInitiator();
        lastError = reason;
        return SessionStatus.disconnected(reason);
    }

    private SessionStatus currentStatus() {
        Session session = sessionId == null ? null : Session.lookupSession(sessionId);
        int nextOut = 0;
        int nextIn = 0;
        if (session != null) {
            nextOut = session.getExpectedSenderNum();
            nextIn = session.getExpectedTargetNum();
        }
        return new SessionStatus(application.isLoggedOn(), loggingOn, application.isLoggedOn(), settings.compId(),
                settings.targetCompId(), settings.host(), settings.port(), application.logonTime(), 1, nextOut, nextIn, "", 0, "");
    }

    private void stopInitiator() {
        loggingOn = false;
        application.forgetPassword();
        if (initiator != null) {
            initiator.stop();
            initiator = null;
            sessionId = null;
        }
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
