#!/usr/bin/env bash
# Live acceptance coverage for the subscriber inventory lifecycle contract.
# This deliberately talks only to the disposable loopback lab started by lab-tests.yml.
set -euo pipefail

if [[ "${OWPROV_LIFECYCLE_LAB:-}" != "1" ]]; then
  echo "Refusing to write lab fixtures: set OWPROV_LIFECYCLE_LAB=1" >&2
  exit 64
fi

api="${OWPROV_LIFECYCLE_API:-https://localhost:16005/api/v1}"
owsec="${OWPROV_LIFECYCLE_OWSEC:-https://localhost:16001/api/v1}"
pg="${OWPROV_LIFECYCLE_PG_CONTAINER:-postgres}"
kafka="${OWPROV_LIFECYCLE_KAFKA_CONTAINER:-kafka}"
owprov="${OWPROV_LIFECYCLE_OWPROV_CONTAINER:-owprov}"
topic="${OWPROV_LIFECYCLE_TOPIC:-device_lifecycle}"
root_token="${OWPROV_LIFECYCLE_ROOT_TOKEN:-root-test-token}"
run="lifecycle$(date +%s)$RANDOM"
prefix="lab-${run}"
# The API validates MAC-style serials, so every scenario uses exactly 12 hex digits.
serial_base="a1b2c3${run: -4}"
tmp="$(mktemp -d)"
declare -a serials=() subusers=() triggers=()

die() { echo "ERROR: $*" >&2; exit 1; }
note() { echo "[subscriber-lifecycle] $*"; }
sql() { docker exec -i "$pg" psql -v ON_ERROR_STOP=1 -q -t -A -U "${OWPROV_LIFECYCLE_PGUSER:-owprov}" -d "${OWPROV_LIFECYCLE_PGDATABASE:-owprov}" -c "$1"; }
q() { printf "%s" "$1" | sed "s/'/''/g"; }
status() { curl -k -sS -o "$tmp/response" -w '%{http_code}' -X "$1" "$2" -H "Authorization: Bearer $root_token" -H 'Content-Type: application/json' ${3:+--data "$3"}; }
expect_status() { local got; got=$(status "$1" "$2" "${3:-}"); [[ "$got" == "$4" ]] || { cat "$tmp/response" >&2; die "$1 $2: expected HTTP $4, got $got"; }; }
inventory_count() { sql "SELECT COUNT(*) FROM inventory WHERE lower(serialnumber)=lower('$(q "$1")');"; }
subscriber_count() { sql "SELECT COUNT(*) FROM sub_devices4 WHERE lower(serialnumber)=lower('$(q "$1")');"; }
inventory_id() { sql "SELECT id FROM inventory WHERE lower(serialnumber)=lower('$(q "$1")');"; }
venue_of() { sql "SELECT COALESCE(venue,'') FROM inventory WHERE lower(serialnumber)=lower('$(q "$1")');"; }

events_for() {
  # The topic is created fresh for the CI job.  Bounded consumption is retained for
  # local reruns, where a matching run-scoped serial is the only accepted record.
  docker exec "$kafka" /opt/kafka/bin/kafka-console-consumer.sh \
    --bootstrap-server localhost:9092 --topic "$topic" --from-beginning --timeout-ms 3000 \
    --property print.key=true --property key.separator=$'\t' 2>/dev/null \
    | grep -i "$(printf '%s' "$1" | tr '[:upper:]' '[:lower:]')" || true
}
event_count() { events_for "$1" | wc -l | tr -d ' '; }
expect_events() {
  local serial="$1" expected="$2" event="${3:-}" deadline=$((SECONDS + 20)) got
  while (( SECONDS < deadline )); do
    got=$(event_count "$serial")
    [[ "$got" == "$expected" ]] && break
    sleep 1
  done
  got=$(event_count "$serial")
  [[ "$got" == "$expected" ]] || { events_for "$serial" >&2; die "$serial: expected $expected lifecycle record(s), got $got"; }
  if [[ -n "$event" ]]; then
    events_for "$serial" | grep -F '"event":"'"$event"'"' >/dev/null || die "$serial: missing $event payload"
  fi
  # Drain a second bounded window to detect delayed unexpected publication.
  sleep 2
  [[ "$(event_count "$serial")" == "$expected" ]] || die "$serial: event count changed during silence window"
}

cleanup() {
  set +e
  for t in "${triggers[@]}"; do sql "DROP TRIGGER IF EXISTS $t ON inventory;"; done
  sql "DROP FUNCTION IF EXISTS ${prefix}_before(); DROP FUNCTION IF EXISTS ${prefix}_deferred();" >/dev/null 2>&1
  for s in "${serials[@]}"; do
    sql "DELETE FROM sub_devices4 WHERE lower(serialnumber)=lower('$(q "$s")'); DELETE FROM inventory WHERE lower(serialnumber)=lower('$(q "$s")');" >/dev/null 2>&1
  done
  for id in "${subusers[@]}"; do curl -k -sS -X DELETE "$owsec/subuser/$id" -H "Authorization: Bearer $root_token" >/dev/null 2>&1; done
  rm -rf "$tmp"
}
trap cleanup EXIT

docker inspect "$pg" >/dev/null && docker inspect "$kafka" >/dev/null || die "required disposable PostgreSQL/Kafka containers are unavailable"
curl -kfsS "$api/system?command=info" >/dev/null || die "owprov API is unavailable at $api"
docker exec "$kafka" /opt/kafka/bin/kafka-topics.sh --bootstrap-server localhost:9092 --describe --topic "$topic" >/dev/null || die "Kafka topic $topic is unavailable"

make_subuser() {
  local id="$1" payload
  payload="{\"id\":\"$id\",\"userId\":\"$id\",\"email\":\"$id@lab.invalid\",\"name\":\"$id\"}"
  expect_status POST "$owsec/subuser/0" "$payload" 200
  curl -kfsS "$owsec/subuser/$id" -H "Authorization: Bearer $root_token" | grep -F "$id" >/dev/null || die "mock subuser $id was not persisted"
  subusers+=("$id")
}
make_venue() {
  local id="$1" subscriber="$2"
  sql "INSERT INTO venues (id,name,description,notes,created,modified,entity,parent,children,devices,managementpolicy,topology,design,contacts,location,devicerules,tags,deviceconfiguration,sourceip,variables,configurations,maps,managementpolicies,managementroles,boards,subscriber) VALUES ('$id','$id','','[]',1,1,'','','[]','[]','','[]','','[]','','{}','[]','[]','[]','[]','[]','[]','[]','[]','[]','[]','$(q "$subscriber")') ON CONFLICT (id) DO UPDATE SET subscriber=EXCLUDED.subscriber, boards='[]';"
}
create_device() {
  local serial="$1" subscriber="$2" payload
  serials+=("$serial")
  payload="{\"name\":\"$prefix\",\"serialNumber\":\"${serial^^}\",\"subscriberId\":\"$subscriber\",\"deviceGroup\":\"ap\",\"deviceType\":\"edgecore_eap101\",\"locale\":\"en\"}"
  expect_status POST "$api/subscriberDevice/0" "$payload" 200
}
put_locale() { expect_status PUT "$api/subscriberDevice/$1" "{\"locale\":\"$2\"}" "$3"; }

sub="00000000-0000-4000-8000-${run: -12}"
venue_a="${prefix}-venue-a"; venue_b="${prefix}-venue-b"
make_subuser "$sub"; make_venue "$venue_a" "$sub"

# Fresh create: canonical key/payload and persisted inventory identity.
s1="${serial_base}01"; create_device "$s1" "$sub"
[[ "$(inventory_count "$s1")" == 1 && "$(subscriber_count "$s1")" == 1 ]] || die "fresh create did not persist both rows"
id1=$(inventory_id "$s1"); expect_events "$s1" 1 device_added
events_for "$s1" | grep -F "${s1,,}" | grep -F "$id1" >/dev/null || die "create payload/key does not match persisted inventory"

# Duplicate rejection and same/unresolved venue updates must be silent.
expect_status POST "$api/subscriberDevice/0" "{\"name\":\"duplicate\",\"serialNumber\":\"${s1^^}\",\"subscriberId\":\"$sub\",\"deviceGroup\":\"ap\"}" 400
expect_events "$s1" 1
put_locale "$s1" en 200; expect_events "$s1" 1

# Venue assignment, transfer, then unresolved venue preserves the saved venue.
sql "UPDATE venues SET subscriber='' WHERE id='$venue_a';"; make_venue "$venue_b" "$sub"
put_locale "$s1" fr 200; [[ "$(venue_of "$s1")" == "$venue_b" ]] || die "venue transfer did not persist"
expect_events "$s1" 2 device_venue_updated
events_for "$s1" | grep -F '"previousVenueId":"'"$venue_a"'"' >/dev/null || die "venue move missing previous venue"
sql "UPDATE venues SET subscriber='' WHERE id='$venue_b';"
put_locale "$s1" de 200; [[ "$(venue_of "$s1")" == "$venue_b" ]] || die "unresolved venue overwrote saved venue"
expect_events "$s1" 2

# Create faults: zero-row insert and deferred commit both leave no rows or events.
for kind in before deferred; do
  sf="${serial_base}${kind:0:1}2"; serials+=("$sf")
  if [[ "$kind" == before ]]; then
    sql "CREATE OR REPLACE FUNCTION ${prefix}_before() RETURNS trigger LANGUAGE plpgsql AS \$\$ BEGIN IF lower(NEW.serialnumber)=lower('$sf') THEN RETURN NULL; END IF; RETURN NEW; END \$\$; CREATE TRIGGER ${prefix}_before_insert BEFORE INSERT ON inventory FOR EACH ROW EXECUTE FUNCTION ${prefix}_before();"
    triggers+=("${prefix}_before_insert")
  else
    sql "CREATE OR REPLACE FUNCTION ${prefix}_deferred() RETURNS trigger LANGUAGE plpgsql AS \$\$ BEGIN IF lower(NEW.serialnumber)=lower('$sf') THEN RAISE EXCEPTION '${prefix}_commit_marker'; END IF; RETURN NULL; END \$\$; CREATE CONSTRAINT TRIGGER ${prefix}_deferred_insert AFTER INSERT ON inventory DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION ${prefix}_deferred();"
    triggers+=("${prefix}_deferred_insert")
  fi
  expect_status POST "$api/subscriberDevice/0" "{\"name\":\"fault\",\"serialNumber\":\"$sf\",\"subscriberId\":\"$sub\",\"deviceGroup\":\"ap\"}" 500
  [[ "$(inventory_count "$sf")" == 0 && "$(subscriber_count "$sf")" == 0 ]] || die "$kind POST fault left rows"
  expect_events "$sf" 0
  sql "DROP TRIGGER IF EXISTS ${triggers[-1]} ON inventory;"; unset 'triggers[-1]'
  create_device "$sf" "$sub"; [[ "$(inventory_count "$sf")" == 1 ]] || die "POST retry did not persist one inventory row"; expect_events "$sf" 1 device_added
done

# A delete failure happens after the subscriber row is removed; inventory stays and no delete publishes.
sd="${serial_base}d3"; create_device "$sd" "$sub"; did=$(inventory_id "$sd"); expect_events "$sd" 1 device_added
sql "CREATE OR REPLACE FUNCTION ${prefix}_before() RETURNS trigger LANGUAGE plpgsql AS \$\$ BEGIN IF lower(OLD.serialnumber)=lower('$sd') THEN RETURN NULL; END IF; RETURN OLD; END \$\$; CREATE TRIGGER ${prefix}_before_delete BEFORE DELETE ON inventory FOR EACH ROW EXECUTE FUNCTION ${prefix}_before();"; triggers+=("${prefix}_before_delete")
expect_status DELETE "$api/subscriberDevice/$sd" '' 200
[[ "$(subscriber_count "$sd")" == 0 && "$(inventory_count "$sd")" == 1 ]] || die "partial delete state differs from contract"
expect_events "$sd" 1
expect_status DELETE "$api/subscriberDevice/$sd" '' 404; expect_events "$sd" 1
sql "DROP TRIGGER IF EXISTS ${triggers[-1]} ON inventory;"; unset 'triggers[-1]'

# Ordinary delete emits exactly one record carrying the original persisted inventory ID.
so="${serial_base}e4"; create_device "$so" "$sub"; oid=$(inventory_id "$so"); expect_events "$so" 1 device_added
expect_status DELETE "$api/subscriberDevice/$so" '' 200
[[ "$(subscriber_count "$so")" == 0 && "$(inventory_count "$so")" == 0 ]] || die "ordinary delete did not remove both rows"
expect_events "$so" 2 device_deleted
events_for "$so" | grep -F '"event":"device_deleted"' | grep -F "$oid" >/dev/null || die "delete payload did not retain original inventory ID"
expect_status DELETE "$api/subscriberDevice/$so" '' 404; expect_events "$so" 2

note "PASS: create, duplicate/silent updates, venue transfer, POST faults/retry, partial delete, and committed delete verified"
