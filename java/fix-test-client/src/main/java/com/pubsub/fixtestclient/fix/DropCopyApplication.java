// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.fix;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import quickfix.Application;
import quickfix.FieldNotFound;
import quickfix.Message;
import quickfix.SessionID;
import quickfix.field.MsgType;
import quickfix.field.Password;
import quickfix.field.Text;

import java.util.function.Consumer;

/**
 * The QuickFIX/J application of the drop copy session: it puts the password on the Logon, and hands every execution
 * report and refused cancel the venue copies to it to the blotter.
 *
 * Separate from FixApplication, which is the trading session's: the drop copy session sends no orders, needs no
 * proprietary dialect and is never driven by a script, and it is logged on at the same time as the trading session.
 */
public class DropCopyApplication implements Application {

    private static final Logger log = LoggerFactory.getLogger(DropCopyApplication.class);

    private final String password;
    private final Consumer<Message> copies;
    private volatile boolean loggedOn;
    private volatile String lastLogoutReason = "";

    /**
     * @param password the drop copy comp id's password, sent on each Logon
     * @param copies   where each message the venue copies to the session goes
     */
    public DropCopyApplication(String password, Consumer<Message> copies) {
        this.password = password;
        this.copies = copies;
    }

    @Override
    public void onCreate(SessionID sessionId) {
        log.info("Drop copy session created: {}", sessionId);
    }

    @Override
    public void onLogon(SessionID sessionId) {
        log.info("Drop copy session logged on: {}", sessionId);
        loggedOn = true;
        lastLogoutReason = "";
    }

    @Override
    public void onLogout(SessionID sessionId) {
        log.info("Drop copy session logged out: {}", sessionId);
        loggedOn = false;
    }

    @Override
    public void toAdmin(Message message, SessionID sessionId) {
        try {
            if (MsgType.LOGON.equals(message.getHeader().getString(MsgType.FIELD)) && password != null && !password.isEmpty()) {
                message.setField(new Password(password));
            }
        } catch (FieldNotFound ignored) {
            // Every message QuickFIX/J sends has a MsgType.
        }
    }

    @Override
    public void fromAdmin(Message message, SessionID sessionId) {
        try {
            if (MsgType.LOGOUT.equals(message.getHeader().getString(MsgType.FIELD))) {
                lastLogoutReason = message.isSetField(Text.FIELD) ? message.getString(Text.FIELD) : "The drop copy service closed the session";
                log.info("Drop copy session: Logout received: {}", lastLogoutReason);
            }
        } catch (FieldNotFound ignored) {
            // Every message the venue sends has a MsgType.
        }
    }

    @Override
    public void toApp(Message message, SessionID sessionId) {
        // The drop copy session sends no application messages.
    }

    @Override
    public void fromApp(Message message, SessionID sessionId) {
        copies.accept(message);
    }

    /** @return whether the drop copy session is logged on now */
    public boolean isLoggedOn() {
        return loggedOn;
    }

    /** @return the text of the last Logout the venue sent, or empty */
    public String lastLogoutReason() {
        return lastLogoutReason;
    }
}
