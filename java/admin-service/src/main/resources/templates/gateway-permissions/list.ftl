<#import "/templates/layout.ftl" as layout>
<@layout.page title="Gateway Permissions: ${compId}">
<hgroup>
    <h1>Gateway Permissions for ${compId}</h1>
    <p><a href="/comp-ids/${compId}">← Back to CompID</a></p>
</hgroup>
<table>
    <thead>
        <tr>
            <th>Gateway Type</th>
            <th>Enabled</th>
            <th>Created</th>
            <th>Actions</th>
        </tr>
    </thead>
    <tbody>
        <#list permissions as perm>
        <tr>
            <td>${perm.gatewayType()}</td>
            <td>${perm.enabled()?string("Yes","No")}</td>
            <td>${perm.createdAt()!''}</td>
            <td>
                <form method="post"
                      action="/comp-ids/${compId}/gateways/${perm.gatewayType()}/delete"
                      style="display:inline"
                      onsubmit="return confirm('Remove ${perm.gatewayType()}?')">
                    <button type="submit">Remove</button>
                </form>
            </td>
        </tr>
        </#list>
        <#if permissions?size == 0>
        <tr><td colspan="4">No gateway permissions defined.</td></tr>
        </#if>
    </tbody>
</table>
<p>
    <small>
        Each kind of gateway refuses a logon from a comp ID not permitted to use it, whichever
        instance of the gateway it is: <em>order</em> is the FIX and binary order gateways, and
        <em>drop_copy</em> is the drop copy service. A change here reaches the gateways when the
        credentials are next exported and the authentication service next starts, in practice
        the next trading day.
    </small>
</p>
<#if available?size gt 0>
<h2>Add Gateway Permission</h2>
<form method="post" action="/comp-ids/${compId}/gateways">
    <label for="gatewayType">Gateway Type
        <select id="gatewayType" name="gatewayType" required>
            <#list available as type>
            <option value="${type.name()}">${type.description()}</option>
            </#list>
        </select>
    </label>
    <button type="submit">Add</button>
</form>
</#if>
</@layout.page>
