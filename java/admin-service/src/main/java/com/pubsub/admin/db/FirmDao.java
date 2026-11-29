// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.db;

import com.pubsub.admin.model.FirmRow;
import com.pubsub.admin.model.FirmShareChangeRow;
import com.pubsub.admin.model.FirmShareEdit;

import javax.sql.DataSource;
import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Types;
import java.time.OffsetDateTime;
import java.util.ArrayList;
import java.util.List;
import java.util.Optional;

public class FirmDao {
    private final DataSource dataSource;
    private final String table;
    private final String changeTable;

    public FirmDao(DataSource dataSource, String tablePrefix) {
        this.dataSource = dataSource;
        this.table = tablePrefix + "firm";
        this.changeTable = tablePrefix + "firm_share_change";
    }

    public List<FirmRow> listAll() throws SQLException {
        List<FirmRow> rows = new ArrayList<>();
        try (Connection conn = dataSource.getConnection();
             PreparedStatement ps = conn.prepareStatement(
                     "SELECT firm_id, name, enabled, most_new_orders_in_a_day, created_at, updated_at"
                     + " FROM " + table + " ORDER BY firm_id");
             ResultSet rs = ps.executeQuery()) {
            while (rs.next()) {
                rows.add(mapRow(rs));
            }
        }
        return rows;
    }

    public Optional<FirmRow> findById(String firmId) throws SQLException {
        try (Connection conn = dataSource.getConnection();
             PreparedStatement ps = conn.prepareStatement(
                     "SELECT firm_id, name, enabled, most_new_orders_in_a_day, created_at, updated_at"
                     + " FROM " + table + " WHERE firm_id = ?")) {
            ps.setString(1, firmId);
            try (ResultSet rs = ps.executeQuery()) {
                return rs.next() ? Optional.of(mapRow(rs)) : Optional.empty();
            }
        }
    }

    public void insert(String firmId, String name) throws SQLException {
        try (Connection conn = dataSource.getConnection();
             PreparedStatement ps = conn.prepareStatement(
                     "INSERT INTO " + table + " (firm_id, name) VALUES (?, ?)")) {
            ps.setString(1, firmId);
            ps.setString(2, name);
            ps.executeUpdate();
        }
    }

    /**
     * Updates a firm's name, whether it is enabled, and its share, and records a change of share with who made it and
     * why, all in one transaction, so that a share never changes without its record.
     *
     * @param firmId    the firm
     * @param name      its name
     * @param enabled   whether it is enabled
     * @param shareEdit its share before and after, with the reason
     * @param changedBy the administrator making the edit
     * @return the recorded change's id, or 0 when the share does not change
     */
    public long update(String firmId, String name, boolean enabled, FirmShareEdit shareEdit, String changedBy) throws SQLException {
        long changeId = 0;
        try (Connection conn = dataSource.getConnection()) {
            conn.setAutoCommit(false);
            try {
                try (PreparedStatement ps = conn.prepareStatement(
                        "UPDATE " + table
                        + " SET name = ?, enabled = ?, most_new_orders_in_a_day = ?, updated_at = NOW()"
                        + " WHERE firm_id = ?")) {
                    ps.setString(1, name);
                    ps.setBoolean(2, enabled);
                    setShare(ps, 3, shareEdit.newShare());
                    ps.setString(4, firmId);
                    ps.executeUpdate();
                }
                if (shareEdit.changes()) {
                    try (PreparedStatement ps = conn.prepareStatement(
                            "INSERT INTO " + changeTable
                            + " (firm_id, changed_by, old_share, new_share, applied_today_as_well, reason) VALUES (?, ?, ?, ?, FALSE, ?)"
                            + " RETURNING change_id")) {
                        ps.setString(1, firmId);
                        ps.setString(2, changedBy);
                        setShare(ps, 3, shareEdit.oldShare());
                        setShare(ps, 4, shareEdit.newShare());
                        ps.setString(5, shareEdit.reason());
                        try (ResultSet rs = ps.executeQuery()) {
                            rs.next();
                            changeId = rs.getLong(1);
                        }
                    }
                }
                conn.commit();
            } catch (SQLException e) {
                conn.rollback();
                throw e;
            }
        }
        return changeId;
    }

    /**
     * Records that a change of share was made for the current trading day as well, once the leading sequencer has
     * written it into its WAL.
     *
     * @param changeId the recorded change
     */
    public void markAppliedTodayAsWell(long changeId) throws SQLException {
        try (Connection conn = dataSource.getConnection();
             PreparedStatement ps = conn.prepareStatement(
                     "UPDATE " + changeTable + " SET applied_today_as_well = TRUE WHERE change_id = ?")) {
            ps.setLong(1, changeId);
            ps.executeUpdate();
        }
    }

    /**
     * Every recorded change of a firm's share, newest first.
     *
     * @param firmId the firm
     * @return its changes
     */
    public List<FirmShareChangeRow> listShareChanges(String firmId) throws SQLException {
        List<FirmShareChangeRow> rows = new ArrayList<>();
        try (Connection conn = dataSource.getConnection();
             PreparedStatement ps = conn.prepareStatement(
                     "SELECT changed_at, changed_by, old_share, new_share, applied_today_as_well, reason"
                     + " FROM " + changeTable + " WHERE firm_id = ? ORDER BY changed_at DESC, change_id DESC")) {
            ps.setString(1, firmId);
            try (ResultSet rs = ps.executeQuery()) {
                while (rs.next()) {
                    rows.add(new FirmShareChangeRow(
                            rs.getObject("changed_at", OffsetDateTime.class),
                            rs.getString("changed_by"),
                            rs.getObject("old_share", Long.class),
                            rs.getObject("new_share", Long.class),
                            rs.getBoolean("applied_today_as_well"),
                            rs.getString("reason")));
                }
            }
        }
        return rows;
    }

    private static void setShare(PreparedStatement ps, int index, Long share) throws SQLException {
        if (share == null) {
            ps.setNull(index, Types.BIGINT);
        } else {
            ps.setLong(index, share);
        }
    }

    public void delete(String firmId) throws SQLException {
        try (Connection conn = dataSource.getConnection();
             PreparedStatement ps = conn.prepareStatement(
                     "DELETE FROM " + table + " WHERE firm_id = ?")) {
            ps.setString(1, firmId);
            ps.executeUpdate();
        }
    }

    private FirmRow mapRow(ResultSet rs) throws SQLException {
        return new FirmRow(
                rs.getString("firm_id"),
                rs.getString("name"),
                rs.getBoolean("enabled"),
                rs.getObject("most_new_orders_in_a_day", Long.class),
                rs.getObject("created_at", OffsetDateTime.class),
                rs.getObject("updated_at", OffsetDateTime.class));
    }
}
