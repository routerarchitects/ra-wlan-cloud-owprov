#!/usr/bin/env bash
# Exercise inventory lifecycle events against the disposable workflow services.
set -euo pipefail

fail() {
    printf 'FAIL: %s\n' "$*" >&2
    exit 1
}

if [[ ${OWPROV_LIFECYCLE_LAB:-} != 1 ]]; then
    echo 'Set OWPROV_LIFECYCLE_LAB=1 to permit disposable fixture writes.' >&2
    exit 64
fi

api=${OWPROV_LIFECYCLE_API:-https://localhost:16005/api/v1}
owsec=${OWPROV_LIFECYCLE_OWSEC:-https://localhost:16001/api/v1}
postgres=${OWPROV_LIFECYCLE_PG_CONTAINER:-postgres}
kafka=${OWPROV_LIFECYCLE_KAFKA_CONTAINER:-kafka}
owprov=${OWPROV_LIFECYCLE_OWPROV_CONTAINER:-owprov}
topic=${OWPROV_LIFECYCLE_TOPIC:-device_lifecycle}
token=${OWPROV_LIFECYCLE_ROOT_TOKEN:-root-test-token}
for url in "$api" "$owsec"; do
    [[ $url =~ ^https://(localhost|127\.0\.0\.1):[0-9]+/api/v1$ ]] ||
        fail "Expected a loopback HTTPS API, got $url"
done

run_id=$(cat /proc/sys/kernel/random/uuid)
serial_prefix="02${run_id:0:8}"
sql_prefix="lifecycle_${run_id:0:8}"
operator="lab-$run_id"
device_type=edgecore_eap101
fixture_number=0
fault_function=""
fault_table=inventory
delete_gate_pid=""
work=$(mktemp -d)
trap 'rm -r "$work"' EXIT
declare -a fixture_serials=() fixture_users=() fixture_venues=() fixture_entities=() fixture_configs=()

sql() {
    docker exec -i "$postgres" psql -XqAt -v ON_ERROR_STOP=1 \
        -U "${OWPROV_LIFECYCLE_PGUSER:-owprov}" -d "${OWPROV_LIFECYCLE_PGDATABASE:-owprov}" \
        -c "$1"
}

http() {
    local method=$1 url=$2 expected=$3 status
    local -a body=()
    if [[ $# == 4 ]]; then
        body=(--data "$4")
    fi
    status=$(curl -ksS --max-time 15 -o "$work/body" -w '%{http_code}' \
        -X "$method" -H "Authorization: Bearer $token" -H 'Content-Type: application/json' \
        "${body[@]}" "$url")
    if [[ $status != "$expected" ]]; then
        cat "$work/body" >&2
        fail "$method $url returned HTTP $status, expected $expected"
    fi
}

remove_fault() {
    if [[ -n $fault_function ]]; then
        sql "DROP TRIGGER IF EXISTS $fault_function ON $fault_table;
             DROP FUNCTION IF EXISTS $fault_function();"
        fault_function=""
        fault_table=inventory
    fi
}

close_delete_gate() {
    if [[ -n $delete_gate_pid ]]; then
        printf '%s\n' '\q' >&"$delete_gate_fd"
        exec {delete_gate_fd}>&-
        wait "$delete_gate_pid"
        delete_gate_pid=""
    fi
}

wait_for_db() {
    local condition=$1 deadline=$((SECONDS + 6))
    until [[ $(sql "$condition") == t ]]; do
        (( SECONDS < deadline )) || fail "Database did not reach concurrency test checkpoint"
        sleep 0.05
    done
}

cleanup() {
    local status=$? cleanup_failed=0 value
    set +e
    close_delete_gate || cleanup_failed=1
    remove_fault || cleanup_failed=1
    for value in "${fixture_serials[@]}"; do
        sql "DELETE FROM sub_devices4 WHERE lower(serialnumber)='$value';
             DELETE FROM inventory WHERE lower(serialnumber)='$value';" || cleanup_failed=1
    done
    for value in "${fixture_venues[@]}"; do
        sql "DELETE FROM venues WHERE id='$value';" || cleanup_failed=1
    done
    for value in "${fixture_entities[@]}"; do
        sql "DELETE FROM entities WHERE id='$value';" || cleanup_failed=1
    done
    for value in "${fixture_configs[@]}"; do
        sql "DELETE FROM configurations WHERE id='$value';" || cleanup_failed=1
    done
    for value in "${fixture_users[@]}"; do
        curl -kfsS --max-time 10 -X DELETE -H "Authorization: Bearer $token" \
            "$owsec/subuser/$value" >/dev/null || cleanup_failed=1
    done
    sql "DELETE FROM operators2 WHERE id='$operator';" || cleanup_failed=1
    rm -r "$work"
    if (( cleanup_failed )); then
        echo 'Disposable fixture cleanup failed.' >&2
        (( status != 0 )) || status=1
    fi
    exit "$status"
}

offsets() {
    docker exec "$kafka" /opt/kafka/bin/kafka-get-offsets.sh \
        --bootstrap-server localhost:9092 --topic "$topic" --time -1 > "$1"
    awk -F: -v topic="$topic" '
        NF != 3 || $1 != topic || $2 !~ /^[0-9]+$/ || $3 !~ /^[0-9]+$/ || seen[$2]++ {exit 1}
        END {if (NR == 0) exit 1}
    ' "$1" || fail "Unexpected offsets for topic $topic"
    sort -t: -k2,2n -o "$1" "$1"
}

read_window() {
    local ignored partition start end count
    : > "$work/records"
    while IFS=: read -r ignored partition start; do
        end=$(awk -F: -v partition="$partition" '$2 == partition {print $3}' "$work/after")
        [[ $end =~ ^[0-9]+$ ]] || fail "Missing Kafka partition $partition"
        count=$((end - start))
        (( count >= 0 )) || fail "Kafka end offset regressed in partition $partition"
        if (( count > 0 )); then
            docker exec "$kafka" /opt/kafka/bin/kafka-console-consumer.sh \
                --bootstrap-server localhost:9092 --topic "$topic" --partition "$partition" \
                --offset "$start" --max-messages "$count" --timeout-ms 10000 \
                --property print.key=true --property key.separator=$'\t' > "$work/partition"
            [[ $(wc -l < "$work/partition") == "$count" ]] ||
                fail "Read an incomplete Kafka window in partition $partition"
            cat "$work/partition" >> "$work/records"
        fi
    done < "$work/before"
}

assert_events() {
    local event=$1 saved=${2:-'{}'} previous=${3:-} venue_entity=${4:-} deadline=$((SECONDS + 20))
    # The producer queues messages asynchronously. Wait for a positive event and
    # give the producer a second window to reveal duplicates or unexpected messages.
    if [[ $event != none ]]; then
        offsets "$work/after"
        while cmp -s "$work/before" "$work/after"; do
            (( SECONDS < deadline )) || fail "Timed out waiting for $event on $serial"
            sleep 1
            offsets "$work/after"
        done
    fi
    sleep 2
    offsets "$work/after"
    read_window
    jq -Rsc --arg serial "$serial" '
        split("\n") | map(select(length > 0) | split("\t") |
            {key: .[0], payload: (.[1] | fromjson | .payload)}) |
        map(select((.key | ascii_downcase) == $serial or
            ((.payload.serialNumber // "") | ascii_downcase) == $serial))
    ' "$work/records" > "$work/matching"
    if [[ $event == none ]]; then
        jq -e 'length == 0' "$work/matching" >/dev/null ||
            fail "Unexpected Kafka record for $serial: $(cat "$work/matching")"
        return
    fi
    jq -e --arg key "$serial" --arg event "$event" --arg previous "$previous" \
        --arg venueEntity "$venue_entity" --argjson saved "$saved" '
          length == 1 and (.[0] | .key == $key and (.payload |
            .serialNumber == $key and .event == $event and
            .id == $saved.id and .venueId == $saved.venue and
            (if $saved.venue == "" then .entityId == $saved.entity
             else $venueEntity != "" and .entityId == $venueEntity end) and
            .subscriberId == $saved.subscriber and
            .deviceType == $saved.deviceType and
            (.timestamp | type == "number" and . > 0) and
            if $event == "device_added" then
                .platform == $saved.platform and (has("previousVenueId") | not)
            elif $event == "device_venue_updated" then
                .previousVenueId == $previous and (has("platform") | not)
            else
                (has("platform") or has("previousVenueId") | not)
            end))
        ' "$work/matching" >/dev/null ||
        fail "Expected one $event matching saved inventory for $serial: $(cat "$work/matching")"
}

next_serial() {
    (( fixture_number += 1 ))
    printf -v serial '%s%02x' "$serial_prefix" "$fixture_number"
    [[ $(rows inventory) == 0 && $(rows sub_devices4) == 0 ]] ||
        fail "Fixture serial $serial is already in use"
    fixture_serials+=("$serial")
}

new_fixture() {
    next_serial
    subscriber=$(cat /proc/sys/kernel/random/uuid)
    subscriber_device=""

    local body
    body=$(jq -cn --arg id "$subscriber" \
        '{id:$id, userId:$id, name:$id, email:($id + "@lab.invalid")}')
    http POST "$owsec/subuser/0" 200 "$body"
    fixture_users+=("$subscriber")
    http GET "$owsec/subuser/$subscriber" 200
    jq -e --arg id "$subscriber" '.id == $id' "$work/body" >/dev/null ||
        fail "Mock subuser $subscriber was not saved"
}

rows() {
    sql "SELECT count(*) FROM $1 WHERE lower(serialnumber)='$serial';"
}

expect_rows() {
    [[ $(rows inventory) == "$1" && $(rows sub_devices4) == "$2" ]] ||
        fail "$serial expected $1 inventory and $2 subscriber rows"
}

saved_inventory() {
    sql "SELECT json_build_object('id',id,'venue',venue,'entity',entity,
        'subscriber',subscriber,'deviceType',devicetype,'platform',platform,'locale',locale)
        FROM inventory WHERE lower(serialnumber)='$serial';"
}

expect_venue() {
    local saved=$1 expected=$2
    [[ $(jq -er .venue <<< "$saved") == "$expected" ]] ||
        fail "$serial did not save venue '$expected': $saved"
}

device_request() {
    local method=$1 target=$2 expected=$3 locale=$4 body
    body=$(jq -cn --arg serial "${serial^^}" --arg subscriber "$subscriber" \
        --arg operator "$operator" --arg type "$device_type" --arg locale "$locale" '
        {name:"lifecycle-lab",serialNumber:$serial,subscriberId:$subscriber,
         operatorId:$operator,deviceGroup:"olg",deviceType:$type,locale:$locale}')
    offsets "$work/before"
    http "$method" "$api/subscriberDevice/$target" "$expected" "$body"
}

create_device() {
    device_request POST 0 200 en
    subscriber_device=$(jq -er '.id | select(length > 0)' "$work/body")
    expect_rows 1 1
    local saved
    saved=$(saved_inventory)
    [[ $(jq -er .id <<< "$saved") != "$subscriber_device" ]] ||
        fail "Expected separate subscriber-device and inventory IDs"
    assert_events device_added "$saved" '' "${1:-}"
}

delete_device() {
    offsets "$work/before"
    http DELETE "$api/subscriberDevice/$subscriber_device" "$1"
}

make_entity() {
    local id=$1
    sql "INSERT INTO entities (id,name,description,notes,created,modified,parent,children,venues,devices)
         VALUES ('$id','$id','','[]',1,1,'0000-0000-0000','[]','[]','[]');"
    fixture_entities+=("$id")
}

make_venue() {
    local id=$1 owner=$2 entity=$3 parent=${4:-}
    sql "INSERT INTO venues (id,name,description,notes,created,modified,boards,subscriber,entity,parent)
         VALUES ('$id','$id','','[]',1,1,'[]','$owner','$entity','$parent');"
    fixture_venues+=("$id")
}

attach_test_configuration() {
    local id
    id=$(jq -er .id <<< "$saved")
    config="$operator-config-$fixture_number"
    fixture_configs+=("$config")
    sql "INSERT INTO configurations
            (id,name,description,notes,created,modified,configuration,deviceTypes,inUse,
             subscriberOnly,entity,venue,subscriber)
         VALUES ('$config','$config','','[]',1,1,'[]','[]','[\"inv:$id\"]',true,'','','');
         UPDATE inventory SET deviceconfiguration='$config' WHERE id='$id';"
}

assert_delete_state() {
    local venue=$1 expected=$2 id
    id=$(jq -er .id <<< "$saved")
    [[ $(sql "SELECT count(*) FROM venues WHERE id='$venue' AND devices::jsonb ? '$id';") == "$expected" ]] ||
        fail "Unexpected venue membership for $serial"
    [[ $(sql "SELECT count(*) FROM configurations WHERE id='$config' AND inuse::jsonb ? 'inv:$id';") == "$expected" ]] ||
        fail "Unexpected configuration state for $serial"
    [[ $(sql "SELECT count(*) FROM inventory WHERE id='$id' AND deviceconfiguration='$config';") == "$expected" ]] ||
        fail "Unexpected inventory configuration reference for $serial"
}

admin_create() {
    local status=$1 venue=$2
    offsets "$work/before"
    http POST "$api/inventory/$serial" "$status" \
        "{\"name\":\"lifecycle lab\",\"serialNumber\":\"$serial\",\"venue\":\"$venue\",\"deviceType\":\"$device_type\",\"devClass\":\"any\"}"
}

admin_delete() {
    offsets "$work/before"
    http DELETE "$api/inventory/$serial" "$1"
}

reject_venue_change() {
    local id=$1 field=$2 target=$3 body
    body=$(jq -cn --arg field "$field" --arg target "$target" '{($field): $target}')
    http PUT "$api/venue/$id" 400 "$body"
    jq -e '.ErrorDescription | contains("Venue entity and parent references are immutable")' \
        "$work/body" >/dev/null || fail "Expected the immutability guard for $field"
}

install_fault() {
    local mode=$1 operation=$2 row=NEW
    [[ $operation != DELETE ]] || row=OLD
    fault_function="${sql_prefix}_${fixture_number}_${operation,,}_$mode"
    if [[ $mode == deferred ]]; then
        sql "CREATE FUNCTION $fault_function() RETURNS trigger LANGUAGE plpgsql AS \$\$
             BEGIN RAISE EXCEPTION '${fault_function}_commit_marker'; END; \$\$;
             CREATE CONSTRAINT TRIGGER $fault_function AFTER $operation ON inventory
             DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
             WHEN (lower($row.serialnumber)='$serial') EXECUTE FUNCTION $fault_function();"
    else
        sql "CREATE FUNCTION $fault_function() RETURNS trigger LANGUAGE plpgsql AS \$\$
             BEGIN RETURN NULL; END; \$\$;
             CREATE TRIGGER $fault_function BEFORE $operation ON inventory FOR EACH ROW
             WHEN (lower($row.serialnumber)='$serial') EXECUTE FUNCTION $fault_function();"
    fi
}

rewrite_saved_platform() {
    fault_function="${sql_prefix}_${fixture_number}_platform"
    sql "CREATE FUNCTION $fault_function() RETURNS trigger LANGUAGE plpgsql AS \$\$
         BEGIN NEW.platform='OLG'; RETURN NEW; END; \$\$;
         CREATE TRIGGER $fault_function BEFORE INSERT ON inventory FOR EACH ROW
         WHEN (lower(NEW.serialnumber)='$serial') EXECUTE FUNCTION $fault_function();"
}

require_commit_failure() {
    docker logs "$owprov" > "$work/owprov.log" 2>&1
    grep -F 'Failed to commit database transaction' "$work/owprov.log" |
        grep -F "${fault_function}_commit_marker" >/dev/null ||
        fail "Missing transaction commit error for $fault_function"
}

command -v jq >/dev/null || fail 'jq is required'
http GET "$api/system?command=info" 200
offsets "$work/initial"
[[ $(wc -l < "$work/initial") == 3 ]] || fail "Expected three partitions for $topic"
trap cleanup EXIT
sql "INSERT INTO operators2 (id,name,description,notes,created,modified,registrationid)
     VALUES ('$operator','$operator','','[]',1,1,'$operator');"

entity_a="$operator-entity-a"
entity_b="$operator-entity-b"
venue_a="$operator-a"
venue_b="$operator-b"
venue_parent="$operator-parent"
make_entity "$entity_a"
make_entity "$entity_b"
make_venue "$venue_a" '' "$entity_a"
make_venue "$venue_parent" '' "$entity_b"
make_venue "$venue_b" '' '' "$venue_parent"

reject_venue_change "$venue_a" entity "$entity_b"
reject_venue_change "$venue_b" parent "$venue_a"
reject_venue_change "$venue_b" venue "$venue_a"
[[ $(sql "SELECT entity FROM venues WHERE id='$venue_a';") == "$entity_a" ]] ||
    fail 'Venue entity changed after a rejected update'
[[ $(sql "SELECT parent FROM venues WHERE id='$venue_b';") == "$venue_parent" ]] ||
    fail 'Venue parent changed after a rejected update'
http PUT "$api/venue/$venue_a" 200 "{\"entity\":\"$entity_a\",\"description\":\"lifecycle lab\"}"
echo 'PASS venue owner and parent changes rejected, same owner update accepted'

new_fixture
create_device
saved=$(saved_inventory)
expect_venue "$saved" ''
echo 'PASS POST create 200, both rows saved, one canonical device_added'

device_request POST 0 400 en
expect_rows 1 1
assert_events none
echo 'PASS duplicate POST 400, both rows retained, no event'

sql "UPDATE venues SET subscriber='$subscriber' WHERE id='$venue_a';"
device_request PUT "$subscriber_device" 200 fr
saved=$(saved_inventory)
expect_venue "$saved" "$venue_a"
assert_events device_venue_updated "$saved" '' "$entity_a"
echo 'PASS PUT venue assignment 200, one device_venue_updated with the top-level owning entity'

sql "UPDATE venues SET subscriber='' WHERE id='$venue_a';
     UPDATE venues SET subscriber='$subscriber' WHERE id='$venue_b';"
device_request PUT "$subscriber_device" 200 de
saved=$(saved_inventory)
expect_venue "$saved" "$venue_b"
assert_events device_venue_updated "$saved" "$venue_a" "$entity_b"
echo 'PASS PUT venue transfer 200, one device_venue_updated with the nested venue owning entity'

# A same-venue update previously repaired a missing venue membership.
id=$(jq -er .id <<< "$saved")
sql "UPDATE venues SET devices=(devices::jsonb - '$id')::text WHERE id='$venue_b';"
device_request PUT "$subscriber_device" 200 it
expect_venue "$(saved_inventory)" "$venue_b"
[[ $(sql "SELECT locale FROM inventory WHERE lower(serialnumber)='$serial';") == it ]] ||
    fail 'Same-venue PUT did not sync inventory locale'
assert_events none
[[ $(sql "SELECT count(*) FROM venues WHERE id='$venue_b' AND devices::jsonb ? '$id';") == 1 ]] ||
    fail 'Same-venue PUT did not repair the missing membership'
echo 'PASS PUT same venue 200, locale saved, no event'

sql "UPDATE venues SET subscriber='' WHERE id='$venue_b';"
device_request PUT "$subscriber_device" 200 es
saved=$(saved_inventory)
expect_venue "$saved" "$venue_b"
[[ $(sql "SELECT locale FROM inventory WHERE lower(serialnumber)='$serial';") == es ]] ||
    fail 'Unresolved-venue PUT did not sync inventory locale'
assert_events none
echo 'PASS PUT unresolved venue 200, saved venue preserved, no event'

delete_device 200
expect_rows 0 0
assert_events device_deleted "$saved" '' "$entity_b"
echo 'PASS DELETE 200, both rows removed, one device_deleted with the last owning entity'
delete_device 404
expect_rows 0 0
assert_events none
echo 'PASS repeated DELETE 404, both rows absent, no event'

# Fail a venue membership write after the inventory write succeeds.
new_fixture
from="$operator-membership-from"
to="$operator-membership-to"
make_venue "$from" "$subscriber" "$entity_a"
make_venue "$to" '' "$entity_b"
create_device "$entity_a"
saved=$(saved_inventory)
id=$(jq -er .id <<< "$saved")
sql "UPDATE venues SET subscriber='' WHERE id='$from';
     UPDATE venues SET subscriber='$subscriber' WHERE id='$to';"

fault_function="${sql_prefix}_membership"
fault_table=venues
sql "CREATE FUNCTION $fault_function() RETURNS trigger LANGUAGE plpgsql AS \$\$
     BEGIN RETURN NULL; END; \$\$;
     CREATE TRIGGER $fault_function BEFORE UPDATE OF devices ON venues FOR EACH ROW
     WHEN (NEW.id='$to' AND OLD.devices IS DISTINCT FROM NEW.devices)
     EXECUTE FUNCTION $fault_function();"
device_request PUT "$subscriber_device" 500 fr
expect_rows 1 1
[[ $(saved_inventory) == "$saved" ]] || fail 'Failed membership change did not roll back inventory'
[[ $(sql "SELECT id FROM venues WHERE id IN ('$from','$to') AND devices::jsonb ? '$id';") == "$from" ]] ||
    fail 'Failed membership change did not retain the original venue membership'
assert_events none
echo 'PASS subscriber PUT rolled back inventory and venue membership when the membership write failed'

new_fixture
sql "UPDATE venues SET subscriber='$subscriber' WHERE id='$to';"
device_request POST 0 500 en
expect_rows 0 0
assert_events none
remove_fault
echo 'PASS subscriber POST did not save inventory or publish an event when the membership write failed'

# Change only the configuration reference, plus the required unchanged PUT fields.
new_fixture
create_device
id=$(saved_inventory | jq -er .id)
config_a=$(cat /proc/sys/kernel/random/uuid)
config_b=$(cat /proc/sys/kernel/random/uuid)
fixture_configs+=("$config_a" "$config_b")
sql "INSERT INTO configurations
        (id,name,description,notes,created,modified,configuration,deviceTypes,inUse,subscriberOnly)
     VALUES ('$config_a','$config_a','','[]',1,1,'[]','[]','[]',false),
            ('$config_b','$config_b','','[]',1,1,'[]','[]','[]',false);"
put_body=$(jq -cn --arg serial "${serial^^}" --arg operator "$operator" --arg config "$config_a" '
    {serialNumber:$serial,operatorId:$operator,deviceGroup:"olg",deviceConfiguration:$config}')
http PUT "$api/subscriberDevice/$subscriber_device" 200 "$put_body"
put_body=$(jq -c --arg config "$config_b" '.deviceConfiguration=$config' <<< "$put_body")
install_fault deferred UPDATE
offsets "$work/before"
http PUT "$api/subscriberDevice/$subscriber_device" 500 "$put_body"
require_commit_failure
[[ $(sql "SELECT s.configuration=i.deviceconfiguration AND i.deviceconfiguration='$config_a'
    AND (SELECT array_agg(id::text) FROM configurations
         WHERE id IN ('$config_a','$config_b') AND inuse::jsonb ? 'inv:$id')=ARRAY['$config_a']
    FROM sub_devices4 s JOIN inventory i USING (serialnumber) WHERE s.id='$subscriber_device';") == t ]] ||
    fail 'Failed configuration change left inconsistent references'
assert_events none
remove_fault
offsets "$work/before"
http PUT "$api/subscriberDevice/$subscriber_device" 200 "$put_body"
[[ $(sql "SELECT s.configuration=i.deviceconfiguration AND i.deviceconfiguration='$config_b'
    AND (SELECT array_agg(id::text) FROM configurations
         WHERE id IN ('$config_a','$config_b') AND inuse::jsonb ? 'inv:$id')=ARRAY['$config_b']
    FROM sub_devices4 s JOIN inventory i USING (serialnumber) WHERE s.id='$subscriber_device';") == t ]] ||
    fail 'Identical configuration retry failed to update both references'
assert_events none
echo 'PASS configuration-only PUT rolled back both references and identical retry saved both'

# Pause DELETE after it holds the two device rows, then start PUT on that device.
new_fixture
create_device
saved=$(saved_inventory)
fault_function="${sql_prefix}_pending_delete"
sql "CREATE FUNCTION $fault_function() RETURNS trigger LANGUAGE plpgsql AS \$\$
     BEGIN
         PERFORM set_config('lock_timeout', '10s', true);
         PERFORM pg_advisory_xact_lock(hashtext('$fault_function'));
         RETURN OLD;
     END; \$\$;
     CREATE TRIGGER $fault_function BEFORE DELETE ON inventory FOR EACH ROW
     WHEN (lower(OLD.serialnumber)='$serial') EXECUTE FUNCTION $fault_function();"
mkfifo "$work/delete-gate"
exec {delete_gate_fd}<>"$work/delete-gate"
docker exec -i "$postgres" psql -XqAt -v ON_ERROR_STOP=1 \
    -U "${OWPROV_LIFECYCLE_PGUSER:-owprov}" -d "${OWPROV_LIFECYCLE_PGDATABASE:-owprov}" \
    <"$work/delete-gate" >"$work/delete-gate.log" 2>&1 &
delete_gate_pid=$!
printf "%s\n" "SELECT pg_advisory_lock(hashtext('$fault_function'));" >&"$delete_gate_fd"
wait_for_db "SELECT NOT pg_try_advisory_lock(hashtext('$fault_function'));"
offsets "$work/before"
curl -ksS --max-time 15 -X DELETE -H "Authorization: Bearer $token" \
    -o "$work/deleting-body" -w '%{http_code}' "$api/subscriberDevice/$subscriber_device" \
    >"$work/deleting-status" &
deleting_pid=$!
delete_waiter="SELECT pid FROM pg_stat_activity WHERE wait_event='advisory' AND query ILIKE 'delete from inventory%'"
wait_for_db "SELECT EXISTS ($delete_waiter);"

put_body=$(jq -cn --arg serial "${serial^^}" --arg operator "$operator" '
    {serialNumber:$serial,operatorId:$operator,deviceGroup:"olg",locale:"fr"}')
curl -ksS --max-time 15 -X PUT -H "Authorization: Bearer $token" \
    -H 'Content-Type: application/json' --data "$put_body" -o "$work/updating-body" \
    -w '%{http_code}' "$api/subscriberDevice/$subscriber_device" >"$work/updating-status" &
updating_pid=$!
wait_for_db "SELECT EXISTS (
    SELECT 1 FROM pg_stat_activity p, ($delete_waiter) d
    WHERE d.pid=ANY(pg_blocking_pids(p.pid)));"
close_delete_gate
wait "$deleting_pid"
wait "$updating_pid"
[[ $(cat "$work/deleting-status") == 200 && $(cat "$work/updating-status") == 404 ]] ||
    fail "Expected DELETE 200 and PUT 404 during overlap: $(cat "$work/deleting-body" "$work/updating-body")"
expect_rows 0 0
assert_events device_deleted "$saved"
remove_fault
echo 'PASS concurrent PUT did not recreate inventory after DELETE'

# Self-care cannot move another entity's direct inventory into its subscriber venue.
next_serial
transfer_venue="$operator-entity-transfer"
make_venue "$transfer_venue" 00000000-0000-0000-0000-000000000005 "$entity_b"
offsets "$work/before"
http POST "$api/inventory/$serial" 200 \
    "{\"name\":\"direct inventory\",\"serialNumber\":\"$serial\",\"entity\":\"$entity_a\",\"deviceType\":\"$device_type\",\"devClass\":\"entity\"}"
saved=$(saved_inventory)
id=$(jq -er .id <<< "$saved")
assert_events device_added "$saved"
offsets "$work/before"
(
    token=subscriber-test-token
    http POST "$api/subscriberDevice/0" 404 "{\"serialNumber\":\"$serial\",\"name\":\"claim\",\"deviceGroup\":\"olg\"}"
)
expect_rows 1 0
[[ $(saved_inventory) == "$saved" ]] || fail 'Denied transfer changed the stored placement'
assert_events none
echo 'PASS self-care could not transfer direct inventory across entities'

# A root-authorized claim moves both memberships and reports the venue's owner.
subscriber=$(cat /proc/sys/kernel/random/uuid)
fixture_users+=("$subscriber")
http POST "$owsec/subuser/0" 200 \
    "{\"id\":\"$subscriber\",\"userId\":\"$subscriber\",\"name\":\"$subscriber\",\"email\":\"$subscriber@lab.invalid\"}"
sql "UPDATE venues SET subscriber='$subscriber' WHERE id='$transfer_venue';"
offsets "$work/before"
http POST "$api/subscriberDevice/0" 200 \
    "{\"name\":\"authorized claim\",\"serialNumber\":\"$serial\",\"operatorId\":\"$operator\",\"subscriberId\":\"$subscriber\",\"deviceGroup\":\"olg\",\"deviceType\":\"$device_type\"}"
expect_rows 1 1
saved=$(saved_inventory)
expect_venue "$saved" "$transfer_venue"
[[ $(jq -er .entity <<< "$saved") == '' ]] || fail 'Claim retained a direct entity for venue-attached inventory'
[[ $(sql "SELECT count(*) FROM entities WHERE id='$entity_a' AND devices::jsonb ? '$id';") == 0 &&
   $(sql "SELECT count(*) FROM venues WHERE id='$transfer_venue' AND devices::jsonb ? '$id';") == 1 ]] ||
    fail 'Claim did not transfer the membership'
assert_events device_venue_updated "$saved" '' "$entity_b"
echo 'PASS authorized claim transferred direct inventory and published the owning entity'

for mode in zero_row deferred; do
    new_fixture
    install_fault "$mode" INSERT
    device_request POST 0 500 en
    expect_rows 0 0
    [[ $mode != deferred ]] || require_commit_failure
    assert_events none
    echo "PASS POST $mode 500, neither row saved, no event"
    remove_fault
    create_device
    echo "PASS POST $mode retry 200, both rows saved, one device_added"

    new_fixture
    from="$operator-$mode-from"
    to="$operator-$mode-to"
    make_venue "$from" "$subscriber" "$entity_a"
    make_venue "$to" '' "$entity_b"
    create_device "$entity_a"
    saved=$(saved_inventory)
    expect_venue "$saved" "$from"
    sql "UPDATE venues SET subscriber='' WHERE id='$from';
         UPDATE venues SET subscriber='$subscriber' WHERE id='$to';"
    install_fault "$mode" UPDATE
    device_request PUT "$subscriber_device" 500 fr
    expect_rows 1 1
    [[ $(saved_inventory) == "$saved" ]] || fail 'Failed PUT changed saved inventory identity, venue, or locale'
    [[ $(sql "SELECT locale FROM sub_devices4 WHERE id='$subscriber_device';") == en ]] ||
        fail 'Failed PUT did not roll back the subscriber-device write'
    [[ $mode != deferred ]] || require_commit_failure
    assert_events none
    echo "PASS PUT $mode 500, original inventory venue retained, no event"
    remove_fault
    device_request PUT "$subscriber_device" 200 de
    saved=$(saved_inventory)
    expect_venue "$saved" "$to"
    assert_events device_venue_updated "$saved" "$from" "$entity_b"
    echo "PASS PUT $mode retry 200, one device_venue_updated with original venue"

    new_fixture
    delete_venue="$operator-$mode-delete"
    make_venue "$delete_venue" "$subscriber" "$entity_a"
    create_device "$entity_a"
    saved=$(saved_inventory)
    attach_test_configuration
    assert_delete_state "$delete_venue" 1
    install_fault "$mode" DELETE
    delete_device 500
    expect_rows 1 1
    [[ $(saved_inventory) == "$saved" ]] || fail 'Failed DELETE changed the original inventory row'
    assert_delete_state "$delete_venue" 1
    [[ $mode != deferred ]] || require_commit_failure
    assert_events none
    echo "PASS subscriber DELETE $mode rolled back both rows, membership and configuration"
    remove_fault
    delete_device 200
    expect_rows 0 0
    assert_delete_state "$delete_venue" 0
    assert_events device_deleted "$saved" '' "$entity_a"
    echo "PASS subscriber DELETE retry $mode removed both rows, membership and configuration"

    next_serial
    install_fault "$mode" INSERT
    admin_create 500 "$venue_a"
    expect_rows 0 0
    [[ $mode != deferred ]] || require_commit_failure
    assert_events none
    echo "PASS admin POST $mode left no inventory or lifecycle event"
    remove_fault
    admin_create 200 "$venue_a"
    expect_rows 1 0
    saved=$(saved_inventory)
    assert_events device_added "$saved" '' "$entity_a"
    attach_test_configuration
    assert_delete_state "$venue_a" 1
    install_fault "$mode" UPDATE
    offsets "$work/before"
    http PUT "$api/inventory/$serial" 500 "{\"venue\":\"$venue_b\",\"devClass\":\"any\"}"
    expect_venue "$(saved_inventory)" "$venue_a"
    assert_delete_state "$venue_a" 1
    [[ $mode != deferred ]] || require_commit_failure
    assert_events none
    echo "PASS admin PUT $mode preserved placement and configuration without publishing"
    remove_fault

    install_fault "$mode" DELETE
    admin_delete 500
    expect_rows 1 0
    assert_delete_state "$venue_a" 1
    [[ $mode != deferred ]] || require_commit_failure
    assert_events none
    echo "PASS admin DELETE $mode preserved inventory, membership and configuration"
    remove_fault
    admin_delete 200
    expect_rows 0 0
    assert_delete_state "$venue_a" 0
    assert_events device_deleted "$saved" '' "$entity_a"
    echo "PASS admin DELETE retry $mode removed inventory, membership and configuration"
done

next_serial
offsets "$work/before"
http POST "$api/inventory/$serial" 200 \
    "{\"name\":\"lifecycle lab\",\"serialNumber\":\"$serial\",\"entity\":\"$entity_a\",\"deviceType\":\"$device_type\",\"devClass\":\"entity\"}"
expect_rows 1 0
saved=$(saved_inventory)
expect_venue "$saved" ''
[[ $(jq -er .entity <<< "$saved") == "$entity_a" ]] || fail 'Direct inventory entity did not persist'
assert_events device_added "$saved"
echo 'PASS direct entity inventory creation reports entityId with an empty venueId'

new_fixture
make_venue "$operator-orphan" "$subscriber" '' "$operator-missing-parent"
device_request POST 0 500 en
expect_rows 0 0
assert_events none
echo 'PASS unresolved venue ownership rejected without saving inventory or publishing'

new_fixture
make_venue "$operator-conflict" "$subscriber" "$entity_a" "$venue_parent"
device_request POST 0 500 en
expect_rows 0 0
assert_events none
echo 'PASS conflicting venue ownership rejected without saving inventory or publishing'

# Delay only the first update, giving both requests time to observe the original
# placement on implementations that read the inventory row before locking it.
next_serial
rewrite_saved_platform
admin_create 200 "$venue_a"
saved=$(saved_inventory)
[[ $(jq -er .platform <<< "$saved") == OLG ]] || fail 'Admin create fixture did not change saved platform'
assert_events device_added "$saved" '' "$entity_a"
remove_fault
echo 'PASS admin POST published one device_added with the saved platform'
fault_function="${sql_prefix}_${fixture_number}_move"
sql "CREATE FUNCTION $fault_function() RETURNS trigger LANGUAGE plpgsql AS \$\$
     BEGIN IF OLD.venue='$venue_a' THEN PERFORM pg_sleep(0.6); END IF; RETURN NEW; END; \$\$;
     CREATE TRIGGER $fault_function BEFORE UPDATE ON inventory FOR EACH ROW
     WHEN (lower(NEW.serialnumber)='$serial') EXECUTE FUNCTION $fault_function();"
offsets "$work/before"
for request in first second; do
    curl -kfsS --max-time 15 -X PUT -H "Authorization: Bearer $token" \
         -H 'Content-Type: application/json' --data "{\"venue\":\"$venue_b\",\"devClass\":\"any\"}" \
         "$api/inventory/$serial" > "$work/move-$request" &
    if [[ $request == first ]]; then
        first_move=$!
    else
        second_move=$!
    fi
done
wait "$first_move"
wait "$second_move"
remove_fault
saved=$(saved_inventory)
expect_venue "$saved" "$venue_b"
assert_events device_venue_updated "$saved" "$venue_a" "$entity_b"
id=$(jq -er .id <<< "$saved")
[[ $(sql "SELECT id FROM venues WHERE id IN ('$venue_a','$venue_b') AND devices::jsonb ? '$id';") == "$venue_b" ]] ||
    fail 'Concurrent update left incorrect venue memberships'
echo 'PASS concurrent same-destination admin PUTs published one move and saved one membership'

# Model an older installation with a missing parent by breaking a disposable venue
# after a valid device was saved. Restore the parent and verify that DELETE retries.
new_fixture
legacy_venue="$operator-legacy"
make_venue "$legacy_venue" "$subscriber" '' "$venue_parent"
create_device "$entity_b"
saved=$(saved_inventory)
attach_test_configuration
sql "UPDATE venues SET parent='$operator-missing-parent' WHERE id='$legacy_venue';"
delete_device 400
jq -er '.ErrorDescription | contains("Repair the inventory venue ownership")' "$work/body" >/dev/null
expect_rows 1 1
assert_delete_state "$legacy_venue" 1
assert_events none
sql "UPDATE venues SET parent='$venue_parent' WHERE id='$legacy_venue';"
delete_device 200
expect_rows 0 0
assert_delete_state "$legacy_venue" 0
assert_events device_deleted "$saved" '' "$entity_b"
echo 'PASS subscriber DELETE reported invalid legacy ownership and succeeded after repair'

next_serial
legacy_venue="$operator-admin-legacy"
make_venue "$legacy_venue" '' '' "$venue_parent"
admin_create 200 "$legacy_venue"
saved=$(saved_inventory)
assert_events device_added "$saved" '' "$entity_b"
attach_test_configuration
sql "UPDATE venues SET entity='$entity_a' WHERE id='$legacy_venue';"
admin_delete 400
jq -er '.ErrorDescription | contains("Repair the inventory venue ownership")' "$work/body" >/dev/null
expect_rows 1 0
assert_delete_state "$legacy_venue" 1
assert_events none
sql "UPDATE venues SET entity='' WHERE id='$legacy_venue';"
admin_delete 200
expect_rows 0 0
assert_delete_state "$legacy_venue" 0
assert_events device_deleted "$saved" '' "$entity_b"
echo 'PASS admin DELETE reported conflicting legacy ownership and succeeded after repair'

# Save a value different from what the discovery code proposed. The Kafka
# event must use the row PostgreSQL persisted.
next_serial
rewrite_saved_platform
offsets "$work/before"
ping=$(jq -cn --arg sn "$serial" --arg type "$device_type"     '{payload:{ping:{serialNumber:$sn,compatible:$type,connectionIp:"192.0.2.10",locale:"en"}}}')
printf '%s\t%s\n' "$serial" "$ping" | docker exec -i "$kafka" /opt/kafka/bin/kafka-console-producer.sh \
    --bootstrap-server localhost:9092 --topic connection --property parse.key=true \
    --property key.separator=$'\t'
deadline=$((SECONDS + 20))
until [[ $(rows inventory) == 1 ]]; do
    (( SECONDS < deadline )) || fail 'AutoDiscovery did not save inventory'
    sleep 1
done
saved=$(saved_inventory)
[[ $(jq -er .platform <<< "$saved") == OLG ]] || fail 'AutoDiscovery fixture did not change saved platform'
assert_events device_added "$saved"
remove_fault
echo 'PASS AutoDiscovery published one device_added with the saved platform'
