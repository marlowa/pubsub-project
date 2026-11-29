// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.web;

import com.pubsub.admin.db.CompIdDao;
import com.pubsub.admin.db.FirmDao;
import com.pubsub.admin.exception.ConflictException;
import com.pubsub.admin.exception.NotFoundException;
import com.pubsub.admin.model.CompIdRow;
import com.pubsub.admin.model.ThrottleLimits;
import com.pubsub.admin.service.AuthServiceClient;
import com.pubsub.admin.service.ScramCredential;
import com.pubsub.admin.service.ScramDerivation;
import io.javalin.http.BadRequestResponse;
import io.javalin.http.Context;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

import java.io.IOException;
import java.sql.SQLException;
import java.util.HashMap;
import java.util.Map;

public class CompIdHandler {
    private static final Logger log = LoggerFactory.getLogger(CompIdHandler.class);
    private static final int SCRAM_ITERATIONS = 4096;

    private final CompIdDao compIdDao;
    private final FirmDao firmDao;
    private final AuthServiceClient authServiceClient;

    public CompIdHandler(CompIdDao compIdDao, FirmDao firmDao, AuthServiceClient authServiceClient) {
        this.compIdDao = compIdDao;
        this.firmDao = firmDao;
        this.authServiceClient = authServiceClient;
    }

    public void list(Context ctx) throws SQLException {
        String firmId = ctx.queryParam("firmId");
        Map<String, Object> model = new HashMap<>();
        if (firmId != null && !firmId.isBlank()) {
            model.put("compIds", compIdDao.listByFirm(firmId));
            model.put("firmId", firmId);
        } else {
            model.put("compIds", compIdDao.listAll());
        }
        ctx.render("/templates/comp-ids/list.ftl", model);
    }

    public void showNew(Context ctx) throws SQLException {
        String firmId = ctx.pathParam("firmId");
        if (firmDao.findById(firmId).isEmpty()) {
            throw new NotFoundException("Firm not found: " + firmId);
        }
        ctx.render("/templates/comp-ids/form.ftl", Map.of("firmId", firmId));
    }

    public void create(Context ctx) throws SQLException, IOException {
        String firmId = ctx.pathParam("firmId");
        String compId = requireParam(ctx, "compId");
        String password = requireParam(ctx, "password");
        boolean forcePasswordChange = "on".equals(ctx.formParam("forcePasswordChange"));
        ThrottleLimits throttleLimits = parseThrottleLimits(ctx);
        log.info("create: firmId={} compId={} forcePasswordChange={} throttleLimits={}", firmId, compId, forcePasswordChange, throttleLimits);
        if (compIdDao.findById(compId).isPresent()) {
            throw new ConflictException("CompID '" + compId + "' already exists");
        }
        ScramCredential cred = ScramDerivation.derive(password, SCRAM_ITERATIONS);
        compIdDao.insert(compId, firmId, cred, forcePasswordChange, throttleLimits);
        log.debug("create: DB insert done for compId={}", compId);
        if (authServiceClient != null) {
            authServiceClient.setCredential(compId, password, SCRAM_ITERATIONS);
        } else {
            log.warn("create: authServiceClient is null -- skipping auth service notification for compId={}", compId);
        }
        ctx.redirect("/firms/" + firmId);
    }

    public void showEdit(Context ctx) throws SQLException {
        String compId = ctx.pathParam("compId");
        CompIdRow row = compIdDao.findById(compId)
                .orElseThrow(() -> new NotFoundException("CompID not found: " + compId));
        ctx.render("/templates/comp-ids/form.ftl", Map.of("row", row));
    }

    public void update(Context ctx) throws SQLException, IOException {
        String compId = ctx.pathParam("compId");
        CompIdRow existing = compIdDao.findById(compId)
                .orElseThrow(() -> new NotFoundException("CompID not found: " + compId));
        boolean enabled = "on".equals(ctx.formParam("enabled"));
        boolean forcePasswordChange = "on".equals(ctx.formParam("forcePasswordChange"));
        boolean locked = "on".equals(ctx.formParam("locked"));
        String lockedReason = ctx.formParam("lockedReason");
        compIdDao.updateStatus(compId, enabled, forcePasswordChange, locked, lockedReason);

        // Cancel-on-disconnect. A blank grace period means "use the gateway's own default"
        // and is stored as NULL, which is deliberately not the same as 0 -- 0 cancels
        // immediately. Anything non-numeric or negative is rejected rather than quietly
        // coerced, because both plausible coercions (0 and null) are real settings with
        // opposite meanings and picking one silently would be a guess about intent.
        boolean cancelOnDisconnectEnabled = "on".equals(ctx.formParam("cancelOnDisconnectEnabled"));
        String gracePeriodParam = ctx.formParam("cancelOnDisconnectGracePeriodSeconds");
        Integer gracePeriodSeconds = null;
        if (gracePeriodParam != null && !gracePeriodParam.isBlank()) {
            try {
                gracePeriodSeconds = Integer.valueOf(gracePeriodParam.trim());
            } catch (NumberFormatException e) {
                throw new BadRequestResponse("Cancel-on-disconnect grace period must be a whole number of seconds,"
                        + " or blank to use the gateway default. Got: " + gracePeriodParam);
            }
            if (gracePeriodSeconds < 0) {
                throw new BadRequestResponse("Cancel-on-disconnect grace period must not be negative. Got: " + gracePeriodSeconds);
            }
        }
        compIdDao.updateCancelOnDisconnect(compId, cancelOnDisconnectEnabled, gracePeriodSeconds);

        // Gateway session provisioning. Blank means "not pinned" and is stored as NULL: the
        // member may log on to any instance. That is deliberately not instance 0, which is
        // not a gateway instance at all. The pairwise rules -- a backup must differ from the
        // primary and cannot stand without one -- are checked in the DAO and again by the
        // database, and reported here rather than surfacing as a constraint violation.
        Integer primaryGatewayInstance = parseGatewayInstance(ctx.formParam("primaryGatewayInstance"), "Primary");
        Integer backupGatewayInstance = parseGatewayInstance(ctx.formParam("backupGatewayInstance"), "Backup");
        if (backupGatewayInstance != null && primaryGatewayInstance == null) {
            throw new BadRequestResponse("A backup gateway instance needs a primary."
                    + " To pin this comp ID to a single instance, set the primary and leave the backup blank.");
        }
        if (backupGatewayInstance != null && backupGatewayInstance.equals(primaryGatewayInstance)) {
            throw new BadRequestResponse("The backup gateway instance must differ from the primary. Both were "
                    + primaryGatewayInstance + ".");
        }
        compIdDao.updateGatewayPinning(compId, primaryGatewayInstance, backupGatewayInstance);
        compIdDao.updateThrottleLimits(compId, parseThrottleLimits(ctx));
        if ((!enabled || locked) && authServiceClient != null) {
            authServiceClient.removeCredential(compId);
        } else if ((!existing.enabled() || existing.locked()) && enabled && !locked && authServiceClient != null) {
            ScramCredential cred = new ScramCredential(
                    existing.storedKey(), existing.serverKey(), existing.salt(), existing.iterations());
            authServiceClient.restoreCredential(compId, cred);
        }
        ctx.redirect("/comp-ids?firmId=" + existing.firmId());
    }

    public void delete(Context ctx) throws SQLException, IOException {
        String compId = ctx.pathParam("compId");
        CompIdRow existing = compIdDao.findById(compId)
                .orElseThrow(() -> new NotFoundException("CompID not found: " + compId));
        compIdDao.delete(compId);
        if (authServiceClient != null) {
            authServiceClient.removeCredential(compId);
        }
        ctx.redirect("/firms/" + existing.firmId());
    }

    public void showSetPassword(Context ctx) throws SQLException {
        String compId = ctx.pathParam("compId");
        compIdDao.findById(compId)
                .orElseThrow(() -> new NotFoundException("CompID not found: " + compId));
        ctx.render("/templates/comp-ids/set-password.ftl", Map.of("compId", compId));
    }

    public void setPassword(Context ctx) throws SQLException, IOException {
        String compId = ctx.pathParam("compId");
        CompIdRow existing = compIdDao.findById(compId)
                .orElseThrow(() -> new NotFoundException("CompID not found: " + compId));
        String password = requireParam(ctx, "password");
        ScramCredential cred = ScramDerivation.derive(password, SCRAM_ITERATIONS);
        compIdDao.updateCredentials(compId, cred);
        if (authServiceClient != null) {
            authServiceClient.setCredential(compId, password, SCRAM_ITERATIONS);
        }
        ctx.redirect("/comp-ids?firmId=" + existing.firmId());
    }

    /**
     * Reads one gateway instance number from the form.
     *
     * <p>Blank is not an error: it means this member is not pinned to that role, and is
     * stored as NULL. Anything else must be a whole number of 1 or greater, because
     * instances are numbered from 1 at every hop from the gateway's own configuration to
     * the WAL envelope — there is no instance 0 to fall back on.
     */
    private static Integer parseGatewayInstance(String param, String role) {
        if (param == null || param.isBlank()) {
            return null;
        }
        int instance;
        try {
            instance = Integer.parseInt(param.trim());
        } catch (NumberFormatException e) {
            throw new BadRequestResponse(role + " gateway instance must be a whole number,"
                    + " or blank to leave this comp ID unpinned. Got: " + param);
        }
        if (instance < 1) {
            throw new BadRequestResponse(role + " gateway instance must be 1 or greater;"
                    + " instances are numbered from 1. Got: " + instance);
        }
        return instance;
    }

    /**
     * Reads the three throttle limits from the form, used both when a comp id is created and
     * when it is edited.
     *
     * <p>Blank means 0, no limit, which is also what a comp id created without them gets.
     * Anything else must be a whole number from 0 to {@link ThrottleLimits#MAX_PERMITTED_PER_SECOND},
     * and is refused here rather than by the database constraint, so the operator is told which
     * field was wrong.
     */
    private static ThrottleLimits parseThrottleLimits(Context ctx) {
        int place = parseThrottleLimit(ctx.formParam("maxPlacePerSecond"), "new orders");
        int amend = parseThrottleLimit(ctx.formParam("maxAmendPerSecond"), "amends");
        int cancel = parseThrottleLimit(ctx.formParam("maxCancelPerSecond"), "cancels");
        try {
            return new ThrottleLimits(place, amend, cancel);
        } catch (IllegalArgumentException e) {
            throw new BadRequestResponse(e.getMessage());
        }
    }

    private static int parseThrottleLimit(String param, String kind) {
        if (param == null || param.isBlank()) {
            return 0;
        }
        try {
            return Integer.parseInt(param.trim());
        } catch (NumberFormatException e) {
            throw new BadRequestResponse("The limit on " + kind + " per second must be a whole number from 0 to "
                    + ThrottleLimits.MAX_PERMITTED_PER_SECOND + " (0 means no limit). Got: " + param);
        }
    }

    private static String requireParam(Context ctx, String name) {
        String value = ctx.formParam(name);
        if (value == null || value.isBlank()) {
            throw new IllegalArgumentException("Missing required field: " + name);
        }
        return value.trim();
    }
}
