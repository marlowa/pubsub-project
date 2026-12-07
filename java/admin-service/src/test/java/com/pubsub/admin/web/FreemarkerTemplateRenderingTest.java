// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.web;

import com.pubsub.admin.model.AdminRole;
import com.pubsub.admin.model.AdminUser;
import com.pubsub.admin.model.CompIdRow;
import com.pubsub.admin.model.FirmRow;
import com.pubsub.admin.model.FirmShareChangeRow;
import com.pubsub.admin.model.GatewayPermissionRow;
import com.pubsub.admin.model.GatewayType;
import com.pubsub.admin.model.ThrottleLimits;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.params.ParameterizedTest;
import org.junit.jupiter.params.provider.MethodSource;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.OffsetDateTime;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.stream.Collectors;
import java.util.stream.Stream;

import static org.junit.jupiter.api.Assertions.assertTrue;

/**
 * Renders every Freemarker template against a representative model.
 *
 * This exists because of a bug that reached main and sat there: users/form.ftl opened with
 * {@code <@layout.page title="${user??'Edit User':'New User'}">}, but Freemarker has no ?:
 * ternary operator, so the template failed to parse. Freemarker parses a template as a whole
 * before executing any of it, which means a syntax error anywhere in one makes the entire
 * page fail -- and nothing else catches it. Checkstyle, SpotBugs and JaCoCo do not read .ftl
 * files, and no other test renders a template. GET /admin/users/new and
 * GET /admin/users/{name}/edit returned HTTP 500 from the day the template was written.
 *
 * Two properties are checked. Every template renders without throwing, in each of its
 * branches -- create and edit, empty and populated list, with and without an error message,
 * signed in and not. And every template in the source tree appears in the case list, so adding
 * a template without a case here fails the build rather than going unrendered.
 */
class FreemarkerTemplateRenderingTest {

    /** Rendered directly by no handler: layout.ftl is a macro library pulled in by #import. */
    private static final Set<String> MACRO_ONLY_TEMPLATES = Set.of("layout.ftl");

    private static final OffsetDateTime TIMESTAMP = OffsetDateTime.parse("2026-07-29T12:00:00Z");

    private static final FirmRow FIRM =
            new FirmRow("ACME", "Acme Trading Ltd", true, null, TIMESTAMP, TIMESTAMP);
    private static final FirmRow FIRM_WITH_SHARE =
            new FirmRow("ACME", "Acme Trading Ltd", true, 2_000_000L, TIMESTAMP, TIMESTAMP);
    private static final FirmShareChangeRow SHARE_CHANGE =
            new FirmShareChangeRow(TIMESTAMP, "alice", null, 2_000_000L, false, "a load test needs more");
    private static final FirmShareChangeRow SHARE_CHANGE_TO_DEFAULT =
            new FirmShareChangeRow(TIMESTAMP, "bob", 2_000_000L, null, false, "back to the default");

    private static final CompIdRow COMP_ID = new CompIdRow(
            "ACME_TRADER1", "ACME",
            "0".repeat(64), "1".repeat(64), "2".repeat(32), 4096,
            true, false, 0, false, null,
            null, TIMESTAMP, TIMESTAMP, TIMESTAMP, TIMESTAMP,
            // No per-comp-id grace period: the gateway's own default applies. Renders as an
            // empty field, which is the case a ?c on a null would have thrown on.
            true, null,
            ThrottleLimits.NONE);

    /** A locked row: exercises the nullable lockedReason and lockedAt being populated. */
    private static final CompIdRow LOCKED_COMP_ID = new CompIdRow(
            "ACME_TRADER2", "ACME",
            "0".repeat(64), "1".repeat(64), "2".repeat(32), 4096,
            false, true, 3, true, "Too many failed logins",
            TIMESTAMP, TIMESTAMP, TIMESTAMP, TIMESTAMP, TIMESTAMP,
            // An explicitly provisioned grace period, so the other rendering path is
            // covered too: cancelling enabled with a member-specific 60s window.
            true, 60,
            // Limits on every kind, one of them above 999, so a number rendered with a
            // thousands separator would reach the form and be refused when submitted.
            new ThrottleLimits(50, 10, 100_000));

    private static final GatewayPermissionRow PERMISSION =
            new GatewayPermissionRow("ACME_TRADER1", "order", true, TIMESTAMP);

    private static final AdminUser ADMIN_USER =
            new AdminUser("alice", "$2a$12$hash", AdminRole.ADMIN, false);

    private static final AdminUser VIEWER_USER =
            new AdminUser("bob", "$2a$12$hash", AdminRole.VIEWER, true);

    /** One template rendered with one model. The name is what a failure reports. */
    private record RenderCase(String name, String templatePath, Map<String, Object> model) {
        @Override
        public String toString() {
            return name;
        }
    }

    private static RenderCase renderCase(String name, String template, Object... modelPairs) {
        Map<String, Object> model = new HashMap<>();
        for (int index = 0; index < modelPairs.length; index += 2) {
            model.put((String) modelPairs[index], modelPairs[index + 1]);
        }
        return new RenderCase(name, "/templates/" + template, model);
    }

    private static Stream<RenderCase> renderCases() {
        return Stream.of(
                // Unauthenticated entry points, which carry their own <head>.
                renderCase("login", "login.ftl"),
                renderCase("login with error", "login.ftl",
                        "error", "Invalid username or password."),
                renderCase("setup", "setup.ftl"),
                renderCase("setup with error", "setup.ftl",
                        "error", "Passwords do not match.", "username", "alice"),

                // Rendered inside layout.ftl, so these also exercise the nav bar. The signed-in
                // variants drive the <#if currentUser??> and <#if isAdmin> branches of the nav.
                renderCase("change password", "change-password.ftl"),
                renderCase("change password with error", "change-password.ftl",
                        "error", "Current password is incorrect."),
                renderCase("error page", "error.ftl", "message", "CompID not found: NOPE"),

                renderCase("firms list", "firms/list.ftl", "firms", List.of(FIRM)),
                renderCase("firms list empty", "firms/list.ftl", "firms", List.of()),
                renderCase("firms list as admin", "firms/list.ftl",
                        "firms", List.of(FIRM), "currentUser", "alice", "isAdmin", true),
                renderCase("firms list as viewer", "firms/list.ftl",
                        "firms", List.of(FIRM), "currentUser", "bob", "isAdmin", false),

                renderCase("firm new", "firms/form.ftl"),
                renderCase("firm edit", "firms/form.ftl",
                        "firm", FIRM, "compIds", List.of(COMP_ID, LOCKED_COMP_ID)),
                renderCase("firm edit with no comp ids", "firms/form.ftl",
                        "firm", FIRM, "compIds", List.of()),
                renderCase("firm edit with a share and its changes", "firms/form.ftl",
                        "firm", FIRM_WITH_SHARE, "compIds", List.of(), "shareChanges", List.of(SHARE_CHANGE, SHARE_CHANGE_TO_DEFAULT)),
                renderCase("firm edit with no changes of share", "firms/form.ftl",
                        "firm", FIRM, "compIds", List.of(), "shareChanges", List.of()),
                renderCase("firm edit offering a change for today", "firms/form.ftl",
                        "firm", FIRM, "compIds", List.of(), "shareChanges", List.of(), "canApplyToday", true),
                renderCase("firm edit after a change for today was made", "firms/form.ftl",
                        "firm", FIRM_WITH_SHARE, "compIds", List.of(), "shareChanges", List.of(SHARE_CHANGE), "canApplyToday", true,
                        "shareTodayAnswer", "sequencer_primary: Changed -- firm ACME's share is 2000000", "shareTodayChanged", true),
                renderCase("firm edit after a change for today was refused", "firms/form.ftl",
                        "firm", FIRM_WITH_SHARE, "compIds", List.of(), "shareChanges", List.of(SHARE_CHANGE), "canApplyToday", false,
                        "shareTodayAnswer", "sequencer_primary: SharesWouldNotFit -- nothing was written", "shareTodayChanged", false),

                renderCase("comp ids list", "comp-ids/list.ftl",
                        "compIds", List.of(COMP_ID, LOCKED_COMP_ID)),
                renderCase("comp ids list for firm", "comp-ids/list.ftl",
                        "compIds", List.of(COMP_ID), "firmId", "ACME"),
                renderCase("comp ids list empty", "comp-ids/list.ftl", "compIds", List.of()),

                renderCase("comp id new", "comp-ids/form.ftl", "firmId", "ACME", "gatewayTypes", GatewayType.ALL),
                renderCase("comp id edit", "comp-ids/form.ftl", "row", COMP_ID),
                renderCase("comp id edit locked", "comp-ids/form.ftl", "row", LOCKED_COMP_ID),
                renderCase("comp id set password", "comp-ids/set-password.ftl",
                        "compId", "ACME_TRADER1"),

                renderCase("gateway permissions", "gateway-permissions/list.ftl",
                        "compId", "ACME_TRADER1", "permissions", List.of(PERMISSION), "available", List.of(GatewayType.DROP_COPY)),
                renderCase("gateway permissions empty", "gateway-permissions/list.ftl",
                        "compId", "ACME_TRADER1", "permissions", List.of(), "available", GatewayType.ALL),
                renderCase("gateway permissions all granted", "gateway-permissions/list.ftl",
                        "compId", "ACME_TRADER1", "permissions", List.of(PERMISSION), "available", List.of()),

                renderCase("users list", "users/list.ftl",
                        "users", List.of(ADMIN_USER, VIEWER_USER)),
                renderCase("users list empty", "users/list.ftl", "users", List.of()),
                renderCase("users list with error", "users/list.ftl",
                        "users", List.of(ADMIN_USER), "error", "Cannot delete the last ADMIN user."),

                // The two cases that were returning HTTP 500.
                renderCase("user new", "users/form.ftl"),
                renderCase("user edit", "users/form.ftl", "user", VIEWER_USER),
                renderCase("user edit with error", "users/form.ftl",
                        "user", ADMIN_USER, "error", "Cannot demote the last ADMIN user."),

                renderCase("user reset password", "users/reset-password.ftl",
                        "username", "bob"),
                renderCase("user reset password with error", "users/reset-password.ftl",
                        "username", "bob", "error", "Password must be at least 8 characters."));
    }

    private static FreemarkerRenderer renderer() {
        return new FreemarkerRenderer("PubSub Admin", "", "");
    }

    @ParameterizedTest(name = "{0}")
    @MethodSource("renderCases")
    void templateRenders(RenderCase testCase) {
        // renderTemplate throws RuntimeException on a parse or process failure, so an
        // unhandled escape is the failure -- no assertion needed for that part.
        String html = renderer().renderTemplate(testCase.templatePath(), testCase.model());

        assertTrue(html.contains("</html>"),
                () -> testCase.name() + " produced no complete document:\n" + html);
        assertTrue(html.contains("PubSub Admin"),
                () -> testCase.name() + " did not apply the brand name");
    }

    /**
     * The comp id form shows the limits the row holds when editing, and 0, no limit, when
     * creating. A number rendered with a thousands separator, such as "100,000", would reach the
     * browser and then be refused as not a whole number when the form was submitted.
     */
    @Test
    void compIdFormShowsTheThrottleLimits() {
        String edit = renderer().renderTemplate("/templates/comp-ids/form.ftl", Map.of("row", LOCKED_COMP_ID));
        assertTrue(edit.contains("name=\"maxPlacePerSecond\" min=\"0\" max=\"100000\" step=\"1\" value=\"50\""), edit);
        assertTrue(edit.contains("name=\"maxAmendPerSecond\" min=\"0\" max=\"100000\" step=\"1\" value=\"10\""), edit);
        assertTrue(edit.contains("name=\"maxCancelPerSecond\" min=\"0\" max=\"100000\" step=\"1\" value=\"100000\""), edit);

        String create = renderer().renderTemplate("/templates/comp-ids/form.ftl", Map.of("firmId", "ACME", "gatewayTypes", GatewayType.ALL));
        assertTrue(create.contains("name=\"maxPlacePerSecond\" min=\"0\" max=\"100000\" step=\"1\" value=\"0\""), create);
        assertTrue(create.contains("name=\"maxCancelPerSecond\" min=\"0\" max=\"100000\" step=\"1\" value=\"0\""), create);
    }

    /**
     * The new comp id form offers every kind of gateway, with the order gateways already ticked,
     * so creating a trading comp id needs no extra step, and the drop copy service not ticked, so
     * a trading comp id is not given it by accident.
     */
    @Test
    void newCompIdFormTicksTheOrderGatewaysOnly() {
        String create = renderer().renderTemplate("/templates/comp-ids/form.ftl", Map.of("firmId", "ACME", "gatewayTypes", GatewayType.ALL));
        assertTrue(create.contains("name=\"gatewayTypes\" value=\"order\" checked>"), create);
        assertTrue(create.contains("name=\"gatewayTypes\" value=\"drop_copy\">"), create);
    }

    /**
     * Guards the case list above against drift. A template added without a case here would
     * otherwise never be rendered by any test, which is how the users/form.ftl bug survived.
     */
    @Test
    void everyTemplateHasARenderCase() throws IOException {
        Set<String> onDisk = new TreeSet<>(templateFilesInSourceTree());
        Set<String> covered = new TreeSet<>(renderCases()
                .map(testCase -> testCase.templatePath().substring("/templates/".length()))
                .collect(Collectors.toSet()));

        onDisk.removeAll(MACRO_ONLY_TEMPLATES);

        Set<String> uncovered = new TreeSet<>(onDisk);
        uncovered.removeAll(covered);
        assertTrue(uncovered.isEmpty(),
                "templates with no render case in this test: " + uncovered);

        Set<String> stale = new TreeSet<>(covered);
        stale.removeAll(onDisk);
        assertTrue(stale.isEmpty(),
                "render cases naming templates that no longer exist: " + stale);
    }

    @Test
    void templatesWereActuallyFound() throws IOException {
        // A silent empty walk would make the coverage test above pass vacuously.
        List<String> found = templateFilesInSourceTree();
        assertTrue(found.size() >= 10, "expected the template tree, found: " + found);
    }

    /**
     * Template paths relative to the templates directory, e.g. "firms/list.ftl".
     *
     * Deliberately the source tree and not the classpath. Maven copies resources into
     * target/classes but never prunes ones that have been deleted, so a template removed
     * from the repo lingers there until a clean build -- and the coverage check above would
     * then fail claiming a file needs a render case when it no longer exists. Rendering
     * still goes through the classpath, via the production Freemarker configuration; it is
     * only this inventory that reads the source directory.
     *
     * Surefire runs with the working directory set to the module base directory.
     */
    private static List<String> templateFilesInSourceTree() throws IOException {
        Path root = Paths.get("src", "main", "resources", "templates");
        assertTrue(Files.isDirectory(root),
                "template source directory not found at " + root.toAbsolutePath()
                        + " (working directory is " + Paths.get("").toAbsolutePath() + ")");

        List<String> names = new ArrayList<>();
        try (Stream<Path> walk = Files.walk(root)) {
            walk.filter(Files::isRegularFile)
                    .filter(path -> path.getFileName().toString().endsWith(".ftl"))
                    .forEach(path -> names.add(
                            root.relativize(path).toString().replace('\\', '/')));
        }
        return names;
    }
}
