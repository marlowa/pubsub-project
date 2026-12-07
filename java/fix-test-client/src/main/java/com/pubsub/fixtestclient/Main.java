// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient;

import com.pubsub.fixtestclient.binary.BinaryEngine;
import com.pubsub.fixtestclient.blotter.BlotterStore;
import com.pubsub.fixtestclient.gateway.GatewaySelector;
import com.pubsub.fixtestclient.capture.MessageCapture;
import com.pubsub.fixtestclient.fix.DropCopyApplication;
import com.pubsub.fixtestclient.fix.DropCopyEngine;
import com.pubsub.fixtestclient.fix.FixApplication;
import com.pubsub.fixtestclient.fix.FixEngine;
import com.pubsub.fixtestclient.log.LogBuffer;
import com.pubsub.fixtestclient.script.FixHelper;
import com.pubsub.fixtestclient.script.FixSessionBinding;
import com.pubsub.fixtestclient.script.ScriptRunner;
import com.pubsub.fixtestclient.web.ConfigHandler;
import com.pubsub.fixtestclient.web.LogHandler;
import com.pubsub.fixtestclient.web.LogoHandler;
import com.pubsub.fixtestclient.web.MessagesHandler;
import com.pubsub.fixtestclient.web.ScriptHandler;
import com.pubsub.fixtestclient.web.SessionHandler;
import io.javalin.Javalin;
import io.javalin.http.staticfiles.Location;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

public class Main {

    private static final Logger log = LoggerFactory.getLogger(Main.class);

    public static void main(String[] args) throws Exception {
        String configPath = args.length > 0 ? args[0] : "config/app.toml";
        Config config = Config.load(configPath);

        LogBuffer logBuffer = LogBuffer.getInstance();
        logBuffer.start();

        FixApplication fixApplication = new FixApplication();
        FixEngine fixEngine = new FixEngine(config, fixApplication);

        BlotterStore blotterStore = new BlotterStore();

        // The venue's other front door. One session is live at a time; the selector holds
        // which, so the handlers do not each have to work it out.
        BinaryEngine binaryEngine = new BinaryEngine(config, blotterStore);
        GatewaySelector gateways = new GatewaySelector(fixEngine, binaryEngine, config.defaultGateway());
        fixApplication.setInboundListener(blotterStore::addInbound);

        MessageCapture messageCapture = new MessageCapture(config.outputDir());
        fixApplication.setInboundListener(message -> {
            blotterStore.addInbound(message);
            messageCapture.capture(message);
        });

        // The drop copy session, when the configuration names one: logged on from the start and kept logged on, it adds
        // a copy of every report on the orders of the firm's sessions to the blotter, marked COPY.
        DropCopyEngine dropCopyEngine = config.dropCopy().map(settings -> new DropCopyEngine(settings,
                new DropCopyApplication(settings.password(), blotterStore::addCopy), config.outputDir())).orElse(null);
        if (dropCopyEngine != null) {
            dropCopyEngine.start();
        }

        FixSessionBinding sessionBinding = new FixSessionBinding(fixEngine, config);
        FixHelper fixHelper = new FixHelper();
        ScriptRunner scriptRunner = new ScriptRunner(sessionBinding, fixHelper, messageCapture);

        SessionHandler sessionHandler = new SessionHandler(gateways, config);
        ScriptHandler scriptHandler = new ScriptHandler(scriptRunner, config.scriptsDir());
        MessagesHandler messagesHandler = new MessagesHandler(gateways, blotterStore);
        ConfigHandler configHandler = new ConfigHandler(configPath);
        LogHandler logHandler = new LogHandler(logBuffer);
        LogoHandler logoHandler = new LogoHandler(config.logoPath());

        Javalin app = Javalin.create(cfg -> {
            cfg.staticFiles.add(conf -> {
                conf.hostedPath = "/";
                conf.directory = "/web";
                conf.location = Location.CLASSPATH;
            });
        });

        app.get("/api/session",            sessionHandler::getStatus);
        app.get("/api/session/ports",      sessionHandler::getPorts);
        app.post("/api/session/logon",     sessionHandler::logon);
        app.post("/api/session/logout",    sessionHandler::logout);
        app.get("/api/session/last",       sessionHandler::getLastSession);

        app.get("/api/script",             scriptHandler::getState);
        app.post("/api/script/run",        scriptHandler::run);
        app.post("/api/script/stop",       scriptHandler::stop);
        app.get("/api/scripts",            scriptHandler::listScripts);
        app.get("/api/scripts/{filename}", scriptHandler::loadScript);
        app.post("/api/scripts/save",      scriptHandler::saveScript);

        app.get("/api/messages",              messagesHandler::getBlotter);
        app.post("/api/messages/send",        messagesHandler::send);
        app.post("/api/messages/send-raw",    messagesHandler::sendRaw);
        app.post("/api/messages/cancel",      messagesHandler::cancel);
        app.post("/api/messages/clear",       messagesHandler::clear);

        app.get("/api/config",             configHandler::getConfig);

        app.get("/api/logs",               logHandler::getSnapshot);
        app.sse("/api/logs/stream",        logHandler::stream);

        // Overrides the bundled /web/logo.png static asset when [web] logo_path is set.
        app.get("/logo.png",               logoHandler::getLogo);

        app.exception(IllegalArgumentException.class, (e, ctx) ->
                ctx.status(400).json(java.util.Map.of("error", e.getMessage())));
        app.exception(Exception.class, (e, ctx) -> {
            log.error("Unhandled exception", e);
            ctx.status(500).json(java.util.Map.of("error", "Internal error: " + e.getMessage()));
        });

        app.start(config.serverPort());
        log.info("fix-test-client started on http://localhost:{}", config.serverPort());
    }
}
