// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.web;

import com.pubsub.admin.db.CompIdDao;
import com.pubsub.admin.db.FirmDao;
import com.pubsub.admin.exception.ConflictException;
import com.pubsub.admin.exception.NotFoundException;
import com.pubsub.admin.model.CompIdRow;
import com.pubsub.admin.model.FirmRow;
import com.pubsub.admin.model.FirmShareEdit;
import com.pubsub.admin.service.AuthServiceClient;
import com.pubsub.admin.service.ScramCredential;
import com.pubsub.admin.service.SequencerOperatorClient;
import io.javalin.http.BadRequestResponse;
import io.javalin.http.Context;

import java.io.IOException;
import java.sql.SQLException;
import java.time.LocalDate;
import java.time.format.DateTimeFormatter;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public class FirmHandler {
    private final FirmDao firmDao;
    private final CompIdDao compIdDao;
    private final AuthServiceClient authServiceClient;
    // Asks the sequencers to change a share for the current trading day as well; null when none is configured, and the
    // page then does not offer it.
    private final SequencerOperatorClient sequencerOperatorClient;
    // The trading day the service was started for, or 0, when today's date is taken.
    private final int tradingDay;

    // The session attributes that carry the sequencers' answer to a change for today from the save to the page shown after.
    static final String SHARE_TODAY_ANSWER = "firmShareTodayAnswer";
    static final String SHARE_TODAY_CHANGED = "firmShareTodayChanged";

    public FirmHandler(FirmDao firmDao, CompIdDao compIdDao, AuthServiceClient authServiceClient, SequencerOperatorClient sequencerOperatorClient,
                       int tradingDay) {
        this.firmDao = firmDao;
        this.compIdDao = compIdDao;
        this.authServiceClient = authServiceClient;
        this.sequencerOperatorClient = sequencerOperatorClient;
        this.tradingDay = tradingDay;
    }

    public void list(Context ctx) throws SQLException {
        ctx.render("/templates/firms/list.ftl", Map.of("firms", firmDao.listAll()));
    }

    public void showNew(Context ctx) {
        ctx.render("/templates/firms/form.ftl", Map.of());
    }

    public void create(Context ctx) throws SQLException {
        String firmId = requireParam(ctx, "firmId");
        String name = requireParam(ctx, "name");
        if (firmDao.findById(firmId).isPresent()) {
            throw new ConflictException("Firm '" + firmId + "' already exists");
        }
        firmDao.insert(firmId, name);
        ctx.redirect("/firms");
    }

    public void showEdit(Context ctx) throws SQLException {
        String firmId = ctx.pathParam("firmId");
        FirmRow firm = firmDao.findById(firmId)
                .orElseThrow(() -> new NotFoundException("Firm not found: " + firmId));
        List<CompIdRow> compIds = compIdDao.listByFirm(firmId);
        Map<String, Object> model = new HashMap<>();
        model.put("firm", firm);
        model.put("compIds", compIds);
        model.put("shareChanges", firmDao.listShareChanges(firmId));
        model.put("canApplyToday", sequencerOperatorClient != null);
        String answer = ctx.sessionAttribute(SHARE_TODAY_ANSWER);
        if (answer != null) {
            model.put("shareTodayAnswer", answer);
            model.put("shareTodayChanged", Boolean.TRUE.equals(ctx.sessionAttribute(SHARE_TODAY_CHANGED)));
            ctx.sessionAttribute(SHARE_TODAY_ANSWER, null);
            ctx.sessionAttribute(SHARE_TODAY_CHANGED, null);
        }
        ctx.render("/templates/firms/form.ftl", model);
    }

    public void update(Context ctx) throws SQLException, IOException {
        String firmId = ctx.pathParam("firmId");
        FirmRow existing = firmDao.findById(firmId)
                .orElseThrow(() -> new NotFoundException("Firm not found: " + firmId));
        String name = requireParam(ctx, "name");
        boolean enabled = "on".equals(ctx.formParam("enabled"));
        FirmShareEdit shareEdit;
        try {
            shareEdit = FirmShareEdit.fromForm(existing.mostNewOrdersInADay(), ctx.formParam("mostNewOrdersInADay"), ctx.formParam("shareReason"));
        } catch (IllegalArgumentException e) {
            throw new BadRequestResponse(e.getMessage());
        }
        boolean applyToday = "on".equals(ctx.formParam("applyToday"));
        if (applyToday) {
            requireApplicableToday(shareEdit);
        }
        String administrator = ctx.sessionAttribute(AuthFilter.SESSION_USERNAME);
        long changeId = firmDao.update(firmId, name, enabled, shareEdit, administrator);
        if (applyToday) {
            // Saved first, so that the share is right from the next trading day whatever the sequencers answer; then the
            // leading sequencer is asked to change it for today, and the change is marked as applied today too only once
            // it has written it into its WAL.
            SequencerOperatorClient.Result result = sequencerOperatorClient.changeFirmShare(currentTradingDay(), firmId, shareEdit.newShare(),
                    shareEdit.reason(), administrator);
            if (result.changed() && changeId != 0) {
                firmDao.markAppliedTodayAsWell(changeId);
            }
            ctx.sessionAttribute(SHARE_TODAY_ANSWER, result.explanation());
            ctx.sessionAttribute(SHARE_TODAY_CHANGED, result.changed());
            ctx.redirect("/firms/" + firmId);
            return;
        }
        if (!enabled && authServiceClient != null) {
            removeAllCompIdCredentials(firmId);
        } else if (!existing.enabled() && enabled && authServiceClient != null) {
            restoreAllCompIdCredentials(firmId);
        }
        ctx.redirect("/firms");
    }

    public void delete(Context ctx) throws SQLException, IOException {
        String firmId = ctx.pathParam("firmId");
        if (authServiceClient != null) {
            removeAllCompIdCredentials(firmId);
        }
        firmDao.delete(firmId);
        ctx.redirect("/firms");
    }

    private void removeAllCompIdCredentials(String firmId) throws SQLException, IOException {
        List<CompIdRow> compIds = compIdDao.listByFirm(firmId);
        for (CompIdRow row : compIds) {
            authServiceClient.removeCredential(row.compId());
        }
    }

    private void restoreAllCompIdCredentials(String firmId) throws SQLException, IOException {
        List<CompIdRow> compIds = compIdDao.listByFirm(firmId);
        for (CompIdRow row : compIds) {
            if (row.enabled() && !row.locked()) {
                ScramCredential cred = new ScramCredential(
                        row.storedKey(), row.serverKey(), row.salt(), row.iterations());
                authServiceClient.restoreCredential(row.compId(), cred);
            }
        }
    }

    // A change for today needs the client, a share of the firm's own (the sequencers do not know the default by that name),
    // and a reason, which the WAL records with the change.
    private void requireApplicableToday(FirmShareEdit shareEdit) {
        if (sequencerOperatorClient == null) {
            throw new BadRequestResponse("A change of share for today cannot be made from this page: no sequencer's listener for operators, or no "
                    + "operator's certificate, is configured. Use scripts/operator_firm_share.py.");
        }
        if (shareEdit.newShare() == null) {
            throw new BadRequestResponse("To apply a share today as well, give the share as a number: the sequencers are told a figure, not "
                    + "\"the default\".");
        }
        if (shareEdit.reason().isEmpty()) {
            throw new BadRequestResponse("A reason is required to change a share for today: the sequencer records it with the change.");
        }
    }

    // The trading day the service was started for, or today's date, as scripts/operator_firm_share.py takes it.
    private int currentTradingDay() {
        if (tradingDay != 0) {
            return tradingDay;
        }
        return Integer.parseInt(LocalDate.now().format(DateTimeFormatter.BASIC_ISO_DATE));
    }

    private static String requireParam(Context ctx, String name) {
        String value = ctx.formParam(name);
        if (value == null || value.isBlank()) {
            throw new IllegalArgumentException("Missing required field: " + name);
        }
        return value.trim();
    }
}
