// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.web;

import freemarker.template.Configuration;
import freemarker.template.Template;
import io.javalin.http.Context;
import io.javalin.rendering.FileRenderer;

import com.pubsub.admin.model.VenuePhase;
import java.io.IOException;
import java.io.StringWriter;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.HashMap;
import java.util.Map;

/** Adapts Freemarker to Javalin's FileRenderer interface. */
public class FreemarkerRenderer implements FileRenderer {
    private final Configuration cfg;
    private final String brandName;
    private final String brandLogoUrl;
    private final String brandCss;
    private final VenuePhase venuePhase;

    public FreemarkerRenderer(String brandName, String brandLogoUrl, String brandCssFile) {
        this(brandName, brandLogoUrl, brandCssFile, new VenuePhase());
    }

    /** As the constructor without @p venuePhase, and shows on every page the trading phase @p venuePhase holds. */
    public FreemarkerRenderer(String brandName, String brandLogoUrl, String brandCssFile, VenuePhase venuePhase) {
        this.venuePhase = venuePhase;
        cfg = new Configuration(Configuration.VERSION_2_3_33);
        cfg.setClassForTemplateLoading(FreemarkerRenderer.class, "/");
        cfg.setDefaultEncoding("UTF-8");

        this.brandName = brandName;
        this.brandLogoUrl = brandLogoUrl;
        this.brandCss = loadBrandCss(brandCssFile);
    }

    @Override
    public String render(String filePath, Map<String, ? extends Object> model, Context context) {
        Map<String, Object> withSession = new HashMap<>(model);

        String username = context.sessionAttribute(AuthFilter.SESSION_USERNAME);
        if (username != null) {
            withSession.put("currentUser", username);
            withSession.put("isAdmin",
                    "ADMIN".equals(context.sessionAttribute(AuthFilter.SESSION_ROLE)));
        }

        return renderTemplate(filePath, withSession);
    }

    /**
     * Renders a template against an already-resolved model, adding only the branding
     * attributes. Split out from {@link #render} so that the templates can be rendered in a
     * test without a Javalin {@link Context}: a Freemarker template is parsed as a whole
     * before any of it executes, so a syntax error anywhere in one is invisible until the
     * page is actually requested. See FreemarkerTemplateRenderingTest.
     */
    String renderTemplate(String filePath, Map<String, ?> model) {
        try {
            String name = filePath.startsWith("/") ? filePath.substring(1) : filePath;
            Template template = cfg.getTemplate(name);

            Map<String, Object> merged = new HashMap<>(model);
            merged.put("brandName", brandName);
            merged.put("brandLogoUrl", brandLogoUrl);
            merged.put("brandCss", brandCss);
            merged.put("venuePhase", venuePhase.describe());

            StringWriter writer = new StringWriter();
            template.process(merged, writer);
            return writer.toString();
        } catch (Exception e) {
            throw new RuntimeException("Freemarker rendering failed for: " + filePath, e);
        }
    }

    private static String loadBrandCss(String brandCssFile) {
        if (brandCssFile == null || brandCssFile.isBlank()) {
            return "";
        }
        Path path = Paths.get(brandCssFile);
        if (!Files.exists(path)) {
            return "";
        }
        try {
            return Files.readString(path);
        } catch (IOException e) {
            return "";
        }
    }
}
