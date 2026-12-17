# The schema registry: installing and running Apicurio

The order activity recorder publishes what happens to each order to Apache Kafka. Each event is encoded with Avro, and carries a number that
says which version of the schema it was written with. A program that reads the events asks the schema registry for the schema with that
number. The registry is Apicurio Registry, with an Apache httpd web server in front of it that checks passwords.

This page is for whoever installs and runs the registry. Why it was chosen, and how the deploy step and the recorder use it, is in
[oar_external_stream.md](../pubsub/oar_external_stream.md), section 8.2. Only an environment whose file says `enabled = true` in its `[oar]`
section needs a registry.

> **Three rules.**
>
> 1. **Never let Apicurio keep its data in memory, which it does unless told otherwise.** If its data is lost, the events already in Kafka
>    cannot be decoded until it has been restored.
> 2. **If its data is lost, load the latest export before anything is registered.** Registering the schemas again could give them different
>    numbers, and the events in Kafka carry the old ones.
> 3. **Only administrators may have access to the machine.** Apicurio believes whatever user name it is sent, so a program on its own machine
>    can do anything to it.

## What happens when the registry is down

**Trading is not affected, and nor is publishing.** The recorder asks the registry only when it starts. If it gets no answer within
`startup_check_timeout`, it logs a warning and publishes.

| What | Effect while the registry is down |
|---|---|
| Trading | None |
| The recorder, running | None |
| The recorder, starting | Waits up to `startup_check_timeout`, logs a warning, and publishes |
| A consumer that already has the schema | None, if it keeps schemas once it has fetched them |
| A consumer that does not have the schema yet | Cannot decode events until the registry is back. The events stay in Kafka for its retention period |
| A deployment of the venue | Stops with an error, because it cannot check or register the schema |

## What it needs

- **A Kafka that is already running.** Apicurio keeps its data there.
- **Apicurio Registry 3.4.0**, the version this project is tested with. It is one file, `apicurio-registry-app-3.4.0-all.tar.gz`, about 160 MB.
  Nothing else is downloaded when it is installed or run.
- **Java 21.** It does not start on Java 17, which the venue's own Java programs use. Both can be installed on one machine.
- **Apache httpd 2.4**, with its module for encrypted connections and the `htpasswd` command.
- **About 500 MB of memory.**

On RHEL8 or Rocky 8 the packages are:

```bash
dnf install java-21-openjdk-headless httpd httpd-tools mod_ssl
```

## Installing it

### 1. Unpack Apicurio

```bash
mkdir /opt/apicurio-registry-3.4.0
tar xzf apicurio-registry-app-3.4.0-all.tar.gz -C /opt/apicurio-registry-3.4.0
```

The program is `quarkus-run.jar` in that directory.

### 2. Give it a user in Kafka

Apicurio logs in to Kafka as a user of its own, with SCRAM-SHA-512, over an encrypted connection. It keeps its data in two topics,
`kafkasql-journal` and `kafkasql-snapshots`, which it creates itself. It also creates a third, `registry-events`, on which it announces
each change made to it, such as a schema registered, for any program that wants to follow them. That topic is not its data. Afterwards,
check three things about the two that are:

- **They are on as many machines as the recorder's topic is.** The events cannot be decoded without them.
- **Kafka never deletes their contents by age or by size.** They are Apicurio's data, not a record of passing events.
- **`min.insync.replicas` is the same as for the recorder's topic.**

```bash
kafka-topics.sh --bootstrap-server <kafka> --command-config <administrator's settings> --describe --topic kafkasql-journal
```

**Give its user these permissions, and make it no superuser.** Anyone who gets onto the registry's machine can read its settings file,
which holds this user's password (rule 3 above). A superuser may do anything in Kafka, including deleting the recorder's topic; this user
may touch only Apicurio's own three topics and its own consumer groups.

```bash
ACL="kafka-acls.sh --bootstrap-server <kafka> --command-config <administrator's settings> --add --allow-principal User:<registry user>"
for topic in kafkasql-journal kafkasql-snapshots registry-events; do
    $ACL --operation Create --operation Describe --operation DescribeConfigs --topic $topic
done
$ACL --operation Read --operation Write --topic kafkasql-journal
$ACL --operation Read --operation Write --topic kafkasql-snapshots
$ACL --operation Write --topic registry-events
$ACL --operation Read --operation Describe --group apicurio- --resource-pattern-type prefixed
```

What each is for:

| Permission | Why Apicurio needs it |
|---|---|
| Create, Describe and DescribeConfigs on its three topics | It creates each topic if it is missing, and checks its settings every time it starts |
| Read on `kafkasql-journal` and `kafkasql-snapshots` | It holds nothing on disk, so each time it starts it reads its data back from them |
| Write on `kafkasql-journal` | Every change, such as a schema registered, is written there. Kafka also refuses to start its producer without some Write permission, and says only "Cluster authorization failed", without logging a refusal |
| Write on `registry-events` | It announces each change there, and the change fails if it cannot |
| Write on `kafkasql-snapshots` | For a snapshot of its data, which saves reading the whole journal when it starts. See below |
| Read and Describe on every consumer group whose name starts `apicurio-` | It reads its topics back through a new consumer group each time it starts, named `apicurio-` and a random suffix. It ignores a fixed group name, by design; `apicurio.kafkasql.consumer.group-prefix` changes the prefix, and the permission must change with it |

All of these except Write on `kafkasql-snapshots` were found by giving the user no permissions and granting only what Kafka refused, until
Apicurio started, registered the recorder's schema, and, started again, still held it. Apicurio 3.4.0 took no snapshot in that test, even
when set to take one every ten seconds, so Write on `kafkasql-snapshots` has not been needed in a test. It is granted because a snapshot is
written to that topic, and without it a snapshot would fail.

Whether Create can be left out, if the Kafka administrator makes the three topics before Apicurio first starts, has not been tried.
Apicurio writes snapshot files to the directory `apicurio.storage.snapshot.location` names, which is
the machine's shared temporary directory unless it is set.

### 3. Configure Apicurio

Put these settings in a file, for example `/etc/apicurio/application.properties`:

```properties
# Connections from this machine only. httpd is on the same machine, and is the only way in.
quarkus.http.host=127.0.0.1
quarkus.http.port=8080
quarkus.management.host=127.0.0.1
quarkus.management.port=9000

# Believe the headers that httpd adds to say who is asking.
apicurio.authn.enabled=true
apicurio.authn.proxy-header.enabled=true
apicurio.auth.role-based-authorization=true
quarkus.oidc.tenant-enabled=false

# Keep the data in Kafka. Without this line it is kept in memory, and lost when Apicurio stops.
apicurio.storage.kind=kafkasql
apicurio.kafkasql.bootstrap.servers=<kafka machine 1>:<port>,<kafka machine 2>:<port>,<kafka machine 3>:<port>
apicurio.kafka.common.security.protocol=SASL_SSL
apicurio.kafka.common.sasl.mechanism=SCRAM-SHA-512
apicurio.kafka.common.sasl.jaas.config=org.apache.kafka.common.security.scram.ScramLoginModule required username="schema_registry" password="${APICURIO_KAFKA_PASSWORD}";
apicurio.kafka.common.ssl.truststore.type=PEM
apicurio.kafka.common.ssl.truststore.location=<the certificate authority that signed Kafka's certificates>
```

The password is not in the file. It comes from the environment variable named there, `APICURIO_KAFKA_PASSWORD`. If the password contains a
quotation mark or a backslash, put a backslash before each of them in the variable's value.

Start it with:

```bash
java -Xmx512m -Dsmallrye.config.locations=/etc/apicurio/application.properties -jar /opt/apicurio-registry-3.4.0/quarkus-run.jar
```

It takes 16 to 25 seconds to become ready. Run it as an ordinary user, by whatever means the site uses to keep its servers running.

### 4. Make the users

httpd checks each user's password against a file of hashes. Make the file with `htpasswd`, which asks for each password. `-c` creates the file,
so use it for the first user only:

```bash
htpasswd -cB /etc/httpd/schema_registry_users deployment
htpasswd -B  /etc/httpd/schema_registry_users oar
```

| User | Who uses it | What it may do |
|---|---|---|
| The name in `[schema_registry_administrator]`, such as `deployment` | The deploy step | Everything. It is the only user that may register a schema |
| The name in `[oar.kafka.registry]`, such as `oar` | The recorder | Read |
| One for each consumer | That consumer | Read |

Only httpd's own user and administrators should be able to read the file.

### 5. Configure httpd

The certificate must name the host that clients connect to, and be signed by the certificate authority that the recorder's and the
consumers' configurations name. Replace `deployment` below if the administrator's user has another name:

```apache
Listen 443 https
<VirtualHost *:443>
    ServerName registry.example.com
    SSLEngine on
    SSLProtocol -all +TLSv1.2 +TLSv1.3
    SSLCertificateFile    /etc/httpd/registry.crt
    SSLCertificateKeyFile /etc/httpd/registry.key
    <Location "/">
        AuthType Basic
        AuthName "Schema registry"
        AuthBasicProvider file
        AuthUserFile /etc/httpd/schema_registry_users
        Require valid-user
        # "set" replaces whatever the client sent under these names. Without these lines a client could say it was anybody.
        RequestHeader set X-Forwarded-User "expr=%{REMOTE_USER}"
        RequestHeader set X-Forwarded-Groups "sr-readonly"
        RequestHeader set X-Forwarded-Groups "sr-admin" "expr=%{REMOTE_USER} == 'deployment'"
        RequestHeader unset Authorization
    </Location>
    ProxyPass "/health/ready" "http://127.0.0.1:9000/health/ready" retry=0
    ProxyPass "/apis/"        "http://127.0.0.1:8080/apis/"        retry=0
</VirtualHost>
```

`mod_ssl`'s package has a configuration of its own that already listens at port 443. Remove its `Listen` line or this one. Where SELinux is
enforced, httpd may not connect to Apicurio until it is allowed to: `setsebool -P httpd_can_network_connect 1`. The container this
arrangement was tested in does not enforce SELinux, so that step has not been tried.

### 6. Tell the venue

In the environment file, `url` in `[oar.kafka.registry]` is `https://<host>/apis/ccompat/v7`, and `trusted_certificates_file` is the
certificate authority. `[schema_registry_administrator]` names the deploy step's user, the environment variable that holds its password, and
`export_directory`, described below. The next deployment registers the schema. Nobody registers one by hand.

## Checking that it works

**Is it ready?** This prints `200` when it is. Use this address for monitoring. Apicurio answers other requests a few seconds before it has read
all its data, and during that time says that schemas it holds do not exist.

```bash
curl --cacert <certificate authority> --user oar --silent --output /dev/null --write-out '%{http_code}\n' https://<host>/health/ready
```

**What does it hold?** There should be one name for each topic, the topic's full name with `-value` added:

```bash
curl --cacert <certificate authority> --user oar https://<host>/apis/ccompat/v7/subjects
```

**Is the recorder content?** When it starts, it logs whether the registry's schema is its own:

| What the recorder logs | What to do |
|---|---|
| That the registry holds its schema, with the number | Nothing |
| A warning that the registry could not be asked | Find out why the registry is down or the password refused. Publishing goes on |
| An error that the registry holds no schema with its number | The registry has probably lost its data. Restore it, as described below. Publishing goes on |
| An error that the schemas differ, and it stops | The configuration came from another release, or something else was registered. Deploy the right release again |

| What a client is told | Usual cause |
|---|---|
| HTTP status 401 | A wrong user name or password |
| HTTP status 403 | A user other than the administrator's tried to change something |
| HTTP status 404 | There is no such schema, or Apicurio has only just started |
| HTTP status 503 | httpd is running and Apicurio is not |

## Backing it up

**Each deployment saves an export of the whole registry** as a zip file in `export_directory`, with the date and time in its name. Only a
deployment registers schemas, so the latest file is always complete. The deployment stops with an error if it cannot save one.

**The directory must survive the loss of the Kafka machines.** Put it on another machine, or include it in the normal backups. The site
has to arrange that. The deployment cannot check it.

To make one by hand:

```bash
curl --cacert <certificate authority> --user deployment --output registry.zip https://<host>/apis/registry/v3/admin/export
```

Back up the file of users, the certificate and its key, and the two configuration files as well. The export does not contain them.

## Restoring it

Do this when Apicurio is running and has lost its data. The signs are the recorder's error above, or a deployment that stops and says
that the registry has lost its data.

1. Check that it really holds nothing. This should print `[]`:

   ```bash
   curl --cacert <certificate authority> --user deployment https://<host>/apis/ccompat/v7/subjects
   ```

   If it lists anything, stop. Loading an export into a registry that holds something has not been tested.

2. Load the latest export. The two headers keep the numbers, so do not leave them out:

   ```bash
   curl --cacert <certificate authority> --user deployment --data-binary @<the export> \
        --header 'Content-Type: application/zip' \
        --header 'X-Registry-Preserve-GlobalId: true' --header 'X-Registry-Preserve-ContentId: true' \
        https://<host>/apis/registry/v3/admin/import
   ```

3. Check that the number is right. `registry_id` in the recorder's deployed configuration must be a number the registry now holds:

   ```bash
   curl --cacert <certificate authority> --user oar https://<host>/apis/ccompat/v7/schemas/ids/<registry_id>/schema
   ```

Neither the venue nor the recorder has to be restarted. Consumers that were waiting for the schema can then decode the events.

`scripts/schema_registry_test.py` tests this: it deletes the registry's two topics, checks that a deployment then refuses to register anything,
loads the export, and checks that every schema has its old number.

## Changing a password or a certificate

- **A user's password.** Run `htpasswd -B` again for that user. httpd reads the file for each request, so it need not be restarted. Then change
  the environment variable the program takes its password from, and restart that program. Between the two the program is refused, which
  the recorder survives, because it asks only when it starts.
- **Apicurio's Kafka password.** Change it in Kafka and in Apicurio's environment variable, and restart Apicurio.
- **httpd's certificate.** Replace the two files and run `apachectl graceful`. If a different authority signed it, every client's
  `trusted_certificates_file` has to change first, or they will refuse to connect.

## Upgrading Apicurio

The registry may be down while this is done, because trading and publishing do not need it.

1. Make an export by hand, as described above, and keep it apart from the others. It is the way back.
2. Unpack the new release in a directory of its own, beside the old one.
3. Run `scripts/schema_registry_test.py` against the new release, on a development machine. It shows whether everything this project asks of
   Apicurio still works.
4. Stop Apicurio, and start the new release with the same configuration file.
5. Check that it is ready, that it lists the same names, and that it holds the number in the recorder's configuration.

**Going back.** A newer release may have changed how the data in Kafka is laid out, so the older release may not be able to read it. If it cannot,
stop Apicurio, delete its two topics, start the older release and load the export from step 1.

---

Back to the [documentation contents](../README.md).
