<#import "/templates/layout.ftl" as layout>
<#if firm??>
    <#assign pageTitle = "Edit Firm: " + firm.firmId()>
<#else>
    <#assign pageTitle = "New Firm">
</#if>
<@layout.page title=pageTitle>
<h1>${pageTitle}</h1>
<#if firm??>
<form method="post" action="/firms/${firm.firmId()}">
    <label for="firmId">Firm ID
        <input type="text" id="firmId" name="firmId"
               value="${firm.firmId()}" readonly>
    </label>
    <label for="name">Name
        <input type="text" id="name" name="name"
               value="${firm.name()}" required maxlength="255">
    </label>
    <label>
        <input type="checkbox" name="enabled" <#if firm.enabled()>checked</#if>>
        Enabled
    </label>
    <label for="mostNewOrdersInADay">Most new orders in a day
        <input type="text" id="mostNewOrdersInADay" name="mostNewOrdersInADay" inputmode="numeric"
               value="<#if firm.mostNewOrdersInADay()??>${firm.mostNewOrdersInADay()?c}</#if>"
               placeholder="blank for the default">
        <small>The most new orders this firm's comp ids together may place in one trading day. Once the firm has
            placed them, its further new orders are refused while every other firm trades on. A change takes
            effect from the next trading day, unless it is applied for today as well.</small>
    </label>
    <label for="shareReason">Reason for changing the share
        <input type="text" id="shareReason" name="shareReason" maxlength="1000"
               placeholder="required when the share changes">
    </label>
    <#if canApplyToday?? && canApplyToday>
    <label>
        <input type="checkbox" name="applyToday">
        Apply the share for today's trading as well
        <small>The leading sequencer is asked to change the share from now on, today, and records the change with
            your name and the reason. It refuses, saying why, if the firms' shares would then add up to more than the
            record of command identifiers allows.</small>
    </label>
    </#if>
    <button type="submit">Update</button>
    <a href="/firms">← Firms</a>
</form>

<#if shareTodayAnswer??>
<article>
    <strong><#if shareTodayChanged>The share is changed for today as well.<#else>The share is NOT changed for today: it takes effect from the next trading day.</#if></strong>
    <pre>${shareTodayAnswer}</pre>
</article>
</#if>

<#if shareChanges?? && shareChanges?has_content>
<h3>Changes of share</h3>
<table>
    <thead>
        <tr>
            <th>When</th>
            <th>By</th>
            <th>From</th>
            <th>To</th>
            <th>Applied today as well</th>
            <th>Reason</th>
        </tr>
    </thead>
    <tbody>
        <#list shareChanges as change>
        <tr>
            <td>${change.changedAt()}</td>
            <td>${change.changedBy()}</td>
            <td><#if change.oldShare()??>${change.oldShare()?c}<#else>default</#if></td>
            <td><#if change.newShare()??>${change.newShare()?c}<#else>default</#if></td>
            <td>${change.appliedTodayAsWell()?string("Yes","No")}</td>
            <td>${change.reason()}</td>
        </tr>
        </#list>
    </tbody>
</table>
</#if>

<hr>
<h2>CompIDs</h2>
<#if compIds?has_content>
<table>
    <thead>
        <tr>
            <th>CompID</th>
            <th>Enabled</th>
            <th>Locked</th>
            <th>Force PW Change</th>
            <th>Actions</th>
        </tr>
    </thead>
    <tbody>
        <#list compIds as row>
        <tr>
            <td>${row.compId()}</td>
            <td>${row.enabled()?string("Yes","No")}</td>
            <td>${row.locked()?string("Yes","No")}</td>
            <td>${row.forcePasswordChange()?string("Yes","No")}</td>
            <td>
                <a href="/comp-ids/${row.compId()}">Edit</a> |
                <form method="post" action="/comp-ids/${row.compId()}/delete"
                      style="display:inline"
                      onsubmit="return confirm('Delete CompID ${row.compId()}?')">
                    <button type="submit">Delete</button>
                </form>
            </td>
        </tr>
        </#list>
    </tbody>
</table>
<#else>
<p>No CompIDs yet.</p>
</#if>

<h3>Add CompID</h3>
<form method="post" action="/firms/${firm.firmId()}/comp-ids">
    <div class="grid">
        <label for="compId">CompID
            <input type="text" id="compId" name="compId" required maxlength="64"
                   placeholder="e.g. ACME_TRADER1">
        </label>
        <label for="password">Initial Password
            <input type="password" id="password" name="password" required>
        </label>
    </div>
    <label>
        <input type="checkbox" name="forcePasswordChange" checked>
        Force password change on first login
    </label>
    <button type="submit">Add CompID</button>
</form>

<#else>
<form method="post" action="/firms">
    <label for="firmId">Firm ID
        <input type="text" id="firmId" name="firmId" required maxlength="32"
               placeholder="e.g. ACME">
    </label>
    <label for="name">Name
        <input type="text" id="name" name="name" required maxlength="255"
               placeholder="e.g. Acme Trading Ltd">
    </label>
    <button type="submit">Create</button>
    <a href="/firms">Cancel</a>
</form>
</#if>
</@layout.page>
