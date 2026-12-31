package multi_instance_tests

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/lib/pq"
)

const (
	LockKeyDec = "5717126566418710529" // 0x4F5750524F560001LL in decimal
)

// SQL query matching PostgreSQL 64-bit bigint advisory lock key splitting across classid and objid
const PGLocksCountQuery = "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND objsubid = 1 AND ((classid::bigint << 32) | (objid::bigint & 4294967295)) = " + LockKeyDec + " AND granted = true"

/*
 * TestPostgresAdvisoryLock_Case1_ConcurrentCoordination
 *
 * DESCRIPTION:
 *   Validates that 5 real OWPROV processes starting simultaneously against PostgreSQL
 *   acquire the startup advisory lock sequentially and complete DB initialization.
 */
func TestPostgresAdvisoryLock_Case1_ConcurrentCoordination(t *testing.T) {
	owprovBin := getOwprovBin()
	if _, err := os.Stat(owprovBin); os.IsNotExist(err) {
		t.Skipf("OWPROV binary not found at %s. Skipping real binary test (set OWPROV_BIN to run).", owprovBin)
	}

	tcDB := setupTestCaseDB(t, "tc1")
	const instanceCount = 5
	tmpDir, err := os.MkdirTemp("", "owprov_go_tc1_*")
	if err != nil {
		t.Fatalf("Failed to create temp dir: %v", err)
	}
	defer os.RemoveAll(tmpDir)

	var wg sync.WaitGroup
	var successCount int32

	t.Logf("Launching %d real OWPROV instances using binary %s against DB %s...", instanceCount, owprovBin, tcDB)

	for i := 1; i <= instanceCount; i++ {
		wg.Add(1)
		go func(instanceID int) {
			defer wg.Done()

			instDir := filepath.Join(tmpDir, fmt.Sprintf("inst_%d", instanceID))
			_ = os.MkdirAll(instDir, 0755)
			configPath := filepath.Join(instDir, "owprov.properties")
			logPath := filepath.Join(instDir, "inst.log")

			if err := writeTestConfig(configPath, tcDB, 60, 16000+instanceID, 17000+instanceID, 18000+instanceID); err != nil {
				t.Errorf("Failed to write config for instance %d: %v", instanceID, err)
				return
			}

			ctx, cancel := context.WithTimeout(context.Background(), 90*time.Second)
			defer cancel()

			cmd := exec.CommandContext(ctx, owprovBin, "--file="+configPath)
			logFile, err := os.Create(logPath)
			if err != nil {
				t.Errorf("Failed to create log file for instance %d: %v", instanceID, err)
				return
			}
			cmd.Stdout = logFile
			cmd.Stderr = logFile

			if err := cmd.Start(); err != nil {
				_ = logFile.Close()
				t.Errorf("Failed to start instance %d: %v", instanceID, err)
				return
			}
			_ = logFile.Close()
			defer func() {
				if cmd.Process != nil {
					_ = cmd.Process.Kill()
					_ = cmd.Wait()
				}
			}()

			deadline := time.Now().Add(80 * time.Second)
			for time.Now().Before(deadline) {
				data, err := os.ReadFile(logPath)
				if err == nil && len(data) > 0 {
					if strings.Contains(string(data), "PostgreSQL startup advisory lock released") {
						atomic.AddInt32(&successCount, 1)
						t.Logf("Instance %d successfully acquired and released startup lock.", instanceID)
						return
					}
				}
				time.Sleep(300 * time.Millisecond)
			}

			data, _ := os.ReadFile(logPath)
			t.Errorf("Instance %d timed out waiting for startup advisory lock release log. Log:\n%s", instanceID, string(data))
		}(i)
	}

	wg.Wait()

	if successCount != int32(instanceCount) {
		t.Fatalf("Expected %d successful OWPROV instance startups, got %d", instanceCount, successCount)
	}
	t.Log("PASS: All 5 real OWPROV instances coordinated startup lock acquisition cleanly.")
}

/*
 * TestPostgresAdvisoryLock_Case2_LockExclusivity
 *
 * DESCRIPTION:
 *   Launches 5 real OWPROV binary processes concurrently and monitors pg_locks
 *   using the corrected classid/objid query for 5717126566418710529.
 *   Asserts that at no point do multiple processes hold the startup lock simultaneously.
 */
func TestPostgresAdvisoryLock_Case2_LockExclusivity(t *testing.T) {
	owprovBin := getOwprovBin()
	if _, err := os.Stat(owprovBin); os.IsNotExist(err) {
		t.Skipf("OWPROV binary not found at %s. Skipping real binary test (set OWPROV_BIN to run).", owprovBin)
	}

	tcDB := setupTestCaseDB(t, "tc2")
	const instanceCount = 5
	tmpDir, err := os.MkdirTemp("", "owprov_go_tc2_*")
	if err != nil {
		t.Fatalf("Failed to create temp dir: %v", err)
	}
	defer os.RemoveAll(tmpDir)

	var cmds []*exec.Cmd
	var logs []string

	t.Logf("Launching %d real OWPROV processes to verify lock exclusivity in pg_locks on DB %s...", instanceCount, tcDB)

	for i := 1; i <= instanceCount; i++ {
		instDir := filepath.Join(tmpDir, fmt.Sprintf("inst_%d", i))
		_ = os.MkdirAll(instDir, 0755)
		cfgPath := filepath.Join(instDir, "owprov.properties")
		logPath := filepath.Join(instDir, "inst.log")
		logs = append(logs, logPath)

		if err := writeTestConfig(cfgPath, tcDB, 60, 16100+i, 17100+i, 18100+i); err != nil {
			t.Fatalf("Failed to write config for instance %d: %v", i, err)
		}

		cmd := exec.Command(owprovBin, "--file="+cfgPath)
		f, err := os.Create(logPath)
		if err != nil {
			t.Fatalf("Failed to create log for instance %d: %v", i, err)
		}
		cmd.Stdout = f
		cmd.Stderr = f

		if err := cmd.Start(); err != nil {
			_ = f.Close()
			t.Fatalf("Failed to start instance %d: %v", i, err)
		}
		_ = f.Close()
		cmds = append(cmds, cmd)
	}

	defer func() {
		for _, c := range cmds {
			if c.Process != nil {
				_ = c.Process.Kill()
				_ = c.Wait()
			}
		}
	}()

	monitorDB, err := sql.Open("postgres", getDBConnStr(tcDB))
	if err != nil {
		t.Fatalf("Failed to open monitor DB connection: %v", err)
	}
	defer monitorDB.Close()

	ctx, cancel := context.WithTimeout(context.Background(), 40*time.Second)
	defer cancel()
	ticker := time.NewTicker(30 * time.Millisecond)
	defer ticker.Stop()

monitorLoop:
	for {
		select {
		case <-ctx.Done():
			break monitorLoop
		case <-ticker.C:
			var count int
			err := monitorDB.QueryRow(PGLocksCountQuery).Scan(&count)
			if err == nil {
				if count > 1 {
					t.Fatalf("MUTEX VIOLATION: Observed %d concurrent locks held by real OWPROV processes!", count)
				}
			}

			// Check if all instances have completed lock lifecycle to break early
			allReleased := true
			for _, logP := range logs {
				data, err := os.ReadFile(logP)
				if err != nil || !strings.Contains(string(data), "PostgreSQL startup advisory lock released") {
					allReleased = false
					break
				}
			}
			if allReleased {
				break monitorLoop
			}
		}
	}

	// Verify all instances completed lock lifecycle
	var acquiredCount, releasedCount int
	for i, logP := range logs {
		data, err := os.ReadFile(logP)
		if err == nil {
			logStr := string(data)
			if strings.Contains(logStr, "PostgreSQL startup advisory lock acquired") {
				acquiredCount++
			}
			if strings.Contains(logStr, "PostgreSQL startup advisory lock released") {
				releasedCount++
			}
		} else {
			t.Errorf("Failed to read log for instance %d: %v", i+1, err)
		}
	}

	if acquiredCount != instanceCount || releasedCount != instanceCount {
		t.Fatalf("Expected all %d instances to acquire and release lock, got acquired=%d released=%d",
			instanceCount, acquiredCount, releasedCount)
	}
	t.Logf("PASS: Real OWPROV processes maintained strict lock exclusivity without mutex violation.")
}

/*
 * TestPostgresAdvisoryLock_Case3_CrashRecovery
 *
 * DESCRIPTION:
 *   Launches 5 real OWPROV processes, dynamically identifies the PID of the process
 *   currently holding the startup advisory lock, kills that real process with SIGKILL,
 *   and verifies that the remaining 4 real OWPROV processes recover and complete startup.
 */
func TestPostgresAdvisoryLock_Case3_CrashRecovery(t *testing.T) {
	owprovBin := getOwprovBin()
	if _, err := os.Stat(owprovBin); os.IsNotExist(err) {
		t.Skipf("OWPROV binary not found at %s. Skipping real binary test (set OWPROV_BIN to run).", owprovBin)
	}

	tcDB := setupTestCaseDB(t, "tc3")
	const instanceCount = 5
	tmpDir, err := os.MkdirTemp("", "owprov_go_tc3_*")
	if err != nil {
		t.Fatalf("Failed to create temp dir: %v", err)
	}
	defer os.RemoveAll(tmpDir)

	var cmds []*exec.Cmd
	var logs []string

	t.Logf("Launching %d real OWPROV processes for crash recovery test on DB %s...", instanceCount, tcDB)

	for i := 1; i <= instanceCount; i++ {
		instDir := filepath.Join(tmpDir, fmt.Sprintf("inst_%d", i))
		_ = os.MkdirAll(instDir, 0755)
		cfgPath := filepath.Join(instDir, "owprov.properties")
		logPath := filepath.Join(instDir, "inst.log")
		logs = append(logs, logPath)

		if err := writeTestConfig(cfgPath, tcDB, 60, 16200+i, 17200+i, 18200+i); err != nil {
			t.Fatalf("Failed to write config for instance %d: %v", i, err)
		}

		cmd := exec.Command(owprovBin, "--file="+cfgPath)
		f, err := os.Create(logPath)
		if err != nil {
			t.Fatalf("Failed to create log for instance %d: %v", i, err)
		}
		cmd.Stdout = f
		cmd.Stderr = f

		if err := cmd.Start(); err != nil {
			_ = f.Close()
			t.Fatalf("Failed to start instance %d: %v", i, err)
		}
		_ = f.Close()
		cmds = append(cmds, cmd)
	}

	defer func() {
		for _, c := range cmds {
			if c.Process != nil {
				_ = c.Process.Kill()
				_ = c.Wait()
			}
		}
	}()

	// Dynamically identify which process acquired the lock and has NOT released it
	holderIdx := -1
	deadline := time.Now().Add(10 * time.Second)
	for time.Now().Before(deadline) {
		for i, logP := range logs {
			data, err := os.ReadFile(logP)
			if err == nil {
				logStr := string(data)
				if strings.Contains(logStr, "PostgreSQL startup advisory lock acquired") &&
					!strings.Contains(logStr, "PostgreSQL startup advisory lock released") {
					holderIdx = i
					break
				}
			}
		}
		if holderIdx != -1 {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}

	if holderIdx == -1 {
		t.Fatalf("Failed to dynamically identify lock-holding OWPROV process.")
	}

	t.Logf("Identified Lock Holder: Real OWPROV Instance %d (PID %d). Sending SIGKILL...", holderIdx+1, cmds[holderIdx].Process.Pid)
	_ = cmds[holderIdx].Process.Kill()
	_ = cmds[holderIdx].Wait()

	// Verify remaining 4 real OWPROV processes complete startup
	recDeadline := time.Now().Add(35 * time.Second)
	recoveredCount := 0

	for time.Now().Before(recDeadline) {
		recoveredCount = 0
		for i, logP := range logs {
			if i != holderIdx {
				data, err := os.ReadFile(logP)
				if err == nil && strings.Contains(string(data), "PostgreSQL startup advisory lock released") {
					recoveredCount++
				}
			}
		}
		if recoveredCount == instanceCount-1 {
			break
		}
		time.Sleep(200 * time.Millisecond)
	}

	if recoveredCount != instanceCount-1 {
		t.Fatalf("Expected %d real OWPROV processes to recover after holder crash, got %d", instanceCount-1, recoveredCount)
	}
	t.Logf("PASS: Remaining %d real OWPROV processes recovered cleanly after holder process crash.", recoveredCount)
}

/*
 * TestPostgresAdvisoryLock_Case4_LockContentionTimeout
 *
 * DESCRIPTION:
 *   Holds the PostgreSQL advisory lock externally via SQL, launches 5 real OWPROV processes
 *   with lock timeout = 3s, and asserts that all 5 real OWPROV processes log the explicit
 *   contention timeout error message and exit.
 */
func TestPostgresAdvisoryLock_Case4_LockContentionTimeout(t *testing.T) {
	owprovBin := getOwprovBin()
	if _, err := os.Stat(owprovBin); os.IsNotExist(err) {
		t.Skipf("OWPROV binary not found at %s. Skipping real binary test (set OWPROV_BIN to run).", owprovBin)
	}

	tcDB := setupTestCaseDB(t, "tc4")
	blockerDB, err := sql.Open("postgres", getDBConnStr(tcDB))
	if err != nil {
		t.Fatalf("Failed to open blocker DB: %v", err)
	}
	defer blockerDB.Close()

	// Pin to a dedicated connection so both lock acquisition and release occur on the same backend session
	conn, err := blockerDB.Conn(context.Background())
	if err != nil {
		t.Fatalf("Failed to acquire dedicated DB connection: %v", err)
	}
	defer conn.Close()

	var acquired bool
	err = conn.QueryRowContext(context.Background(), "SELECT pg_try_advisory_lock("+LockKeyDec+")").Scan(&acquired)
	if err != nil || !acquired {
		t.Fatalf("Failed to acquire external blocking lock: %v", err)
	}
	defer func() {
		var unl bool
		_ = conn.QueryRowContext(context.Background(), "SELECT pg_advisory_unlock("+LockKeyDec+")").Scan(&unl)
	}()

	const instanceCount = 5
	tmpDir, err := os.MkdirTemp("", "owprov_go_tc4_*")
	if err != nil {
		t.Fatalf("Failed to create temp dir: %v", err)
	}
	defer os.RemoveAll(tmpDir)

	var cmds []*exec.Cmd
	var logs []string

	t.Logf("Launching %d real OWPROV processes with lock timeout = 3s while lock is held on DB %s...", instanceCount, tcDB)

	for i := 1; i <= instanceCount; i++ {
		instDir := filepath.Join(tmpDir, fmt.Sprintf("inst_%d", i))
		_ = os.MkdirAll(instDir, 0755)
		cfgPath := filepath.Join(instDir, "owprov.properties")
		logPath := filepath.Join(instDir, "inst.log")
		logs = append(logs, logPath)

		if err := writeTestConfig(cfgPath, tcDB, 3, 16300+i, 17300+i, 18300+i); err != nil {
			t.Fatalf("Failed to write config for instance %d: %v", i, err)
		}

		cmd := exec.Command(owprovBin, "--file="+cfgPath)
		f, err := os.Create(logPath)
		if err != nil {
			t.Fatalf("Failed to create log for instance %d: %v", i, err)
		}
		cmd.Stdout = f
		cmd.Stderr = f

		if err := cmd.Start(); err != nil {
			_ = f.Close()
			t.Fatalf("Failed to start instance %d: %v", i, err)
		}
		_ = f.Close()
		cmds = append(cmds, cmd)
	}

	defer func() {
		for _, c := range cmds {
			if c.Process != nil {
				_ = c.Process.Kill()
				_ = c.Wait()
			}
		}
	}()

	deadline := time.Now().Add(15 * time.Second)
	contentionLoggedCount := 0

	for time.Now().Before(deadline) {
		contentionLoggedCount = 0
		for _, logP := range logs {
			data, err := os.ReadFile(logP)
			if err == nil && strings.Contains(string(data), "lock is held by another instance (observed contention)") {
				contentionLoggedCount++
			}
		}
		if contentionLoggedCount == instanceCount {
			break
		}
		time.Sleep(300 * time.Millisecond)
	}

	if contentionLoggedCount != instanceCount {
		t.Fatalf("Expected all %d real OWPROV processes to log contention timeout, got %d", instanceCount, contentionLoggedCount)
	}
	t.Log("PASS: All 5 real OWPROV processes correctly classified and logged lock contention timeout.")
}

/*
 * TestPostgresAdvisoryLock_Case5_CleanAcquireReleaseLogVerification
 *
 * DESCRIPTION:
 *   Launches a real OWPROV process and verifies log evidence for both explicit
 *   lock acquisition and clean unlock on its dedicated session.
 */
func TestPostgresAdvisoryLock_Case5_CleanAcquireReleaseLogVerification(t *testing.T) {
	owprovBin := getOwprovBin()
	if _, err := os.Stat(owprovBin); os.IsNotExist(err) {
		t.Skipf("OWPROV binary not found at %s. Skipping real binary test (set OWPROV_BIN to run).", owprovBin)
	}

	tcDB := setupTestCaseDB(t, "tc5")
	tmpDir, err := os.MkdirTemp("", "owprov_go_tc5_*")
	if err != nil {
		t.Fatalf("Failed to create temp dir: %v", err)
	}
	defer os.RemoveAll(tmpDir)

	instDir := filepath.Join(tmpDir, "inst_single")
	_ = os.MkdirAll(instDir, 0755)
	cfgPath := filepath.Join(instDir, "owprov.properties")
	logPath := filepath.Join(instDir, "inst.log")

	if err := writeTestConfig(cfgPath, tcDB, 30, 16400, 17400, 18400); err != nil {
		t.Fatalf("Failed to write config: %v", err)
	}

	cmd := exec.Command(owprovBin, "--file="+cfgPath)
	f, err := os.Create(logPath)
	if err != nil {
		t.Fatalf("Failed to create log file: %v", err)
	}
	cmd.Stdout = f
	cmd.Stderr = f

	if err := cmd.Start(); err != nil {
		_ = f.Close()
		t.Fatalf("Failed to start instance: %v", err)
	}
	_ = f.Close()
	defer func() {
		if cmd.Process != nil {
			_ = cmd.Process.Kill()
			_ = cmd.Wait()
		}
	}()

	deadline := time.Now().Add(30 * time.Second)
	success := false

	for time.Now().Before(deadline) {
		data, err := os.ReadFile(logPath)
		if err == nil {
			logStr := string(data)
			if strings.Contains(logStr, "PostgreSQL startup advisory lock acquired") &&
				strings.Contains(logStr, "PostgreSQL startup advisory lock released") {
				success = true
				break
			}
		}
		time.Sleep(300 * time.Millisecond)
	}

	if !success {
		data, _ := os.ReadFile(logPath)
		t.Fatalf("Real OWPROV log missing dedicated session lock acquisition or release evidence. Log:\n%s", string(data))
	}

	t.Log("PASS: Real OWPROV binary acquired and cleanly released lock on dedicated session.")
}

/*
 * TestPostgresAdvisoryLock_Case6_TransientSessionInterruptionRecovery
 *
 * DESCRIPTION:
 *   Validates that when a waiting OWPROV instance has its dedicated advisory-lock PostgreSQL
 *   session terminated (e.g. pg_terminate_backend / transient network interruption),
 *   it logs a warning, reconnects on a fresh dedicated session, continues waiting within the
 *   configured deadline, and acquires the lock when released.
 */
func TestPostgresAdvisoryLock_Case6_TransientSessionInterruptionRecovery(t *testing.T) {
	owprovBin := getOwprovBin()
	if _, err := os.Stat(owprovBin); os.IsNotExist(err) {
		t.Skipf("OWPROV binary not found at %s. Skipping real binary test (set OWPROV_BIN to run).", owprovBin)
	}

	tcDB := setupTestCaseDB(t, "tc6")
	blockerDB, err := sql.Open("postgres", getDBConnStr(tcDB))
	if err != nil {
		t.Fatalf("Failed to open blocker DB: %v", err)
	}
	defer blockerDB.Close()

	conn, err := blockerDB.Conn(context.Background())
	if err != nil {
		t.Fatalf("Failed to acquire dedicated DB connection: %v", err)
	}
	defer conn.Close()

	var blockerPid int
	if err := conn.QueryRowContext(context.Background(), "SELECT pg_backend_pid()").Scan(&blockerPid); err != nil {
		t.Fatalf("Failed to get blocker backend PID: %v", err)
	}

	var acquired bool
	err = conn.QueryRowContext(context.Background(), "SELECT pg_try_advisory_lock("+LockKeyDec+")").Scan(&acquired)
	if err != nil || !acquired {
		t.Fatalf("Failed to acquire external blocking lock: %v", err)
	}
	defer func() {
		var unl bool
		_ = conn.QueryRowContext(context.Background(), "SELECT pg_advisory_unlock("+LockKeyDec+")").Scan(&unl)
	}()

	tmpDir, err := os.MkdirTemp("", "owprov_go_tc6_*")
	if err != nil {
		t.Fatalf("Failed to create temp dir: %v", err)
	}
	defer os.RemoveAll(tmpDir)

	instDir := filepath.Join(tmpDir, "inst_reconnect")
	_ = os.MkdirAll(instDir, 0755)
	cfgPath := filepath.Join(instDir, "owprov.properties")
	logPath := filepath.Join(instDir, "inst.log")

	// Set lock timeout to 30 seconds
	if err := writeTestConfig(cfgPath, tcDB, 30, 16500, 17500, 18500); err != nil {
		t.Fatalf("Failed to write config: %v", err)
	}

	cmd := exec.Command(owprovBin, "--file="+cfgPath)
	f, err := os.Create(logPath)
	if err != nil {
		t.Fatalf("Failed to create log file: %v", err)
	}
	cmd.Stdout = f
	cmd.Stderr = f

	if err := cmd.Start(); err != nil {
		_ = f.Close()
		t.Fatalf("Failed to start instance: %v", err)
	}
	_ = f.Close()
	defer func() {
		if cmd.Process != nil {
			_ = cmd.Process.Kill()
			_ = cmd.Wait()
		}
	}()

	// Uniquely identify the dedicated advisory-lock session backend PID for the waiting OWPROV instance
	// by matching datname, excluding blockerPid/query PID, and matching application_name = 'owprov-startup-lock'
	var owprovBackendPid int
	queryFilter := fmt.Sprintf("SELECT pid FROM pg_stat_activity WHERE datname = '%s' AND pid <> %d AND pid <> pg_backend_pid() AND application_name = 'owprov-startup-lock' LIMIT 1", tcDB, blockerPid)
	waitDeadline := time.Now().Add(10 * time.Second)
	for time.Now().Before(waitDeadline) {
		err := blockerDB.QueryRow(queryFilter).Scan(&owprovBackendPid)
		if err == nil && owprovBackendPid > 0 {
			break
		}
		time.Sleep(100 * time.Millisecond)
	}

	if owprovBackendPid == 0 {
		data, _ := os.ReadFile(logPath)
		var rowsStr string
		rows, err := blockerDB.Query("SELECT pid, datname, application_name, query, state FROM pg_stat_activity")
		if err == nil {
			defer rows.Close()
			for rows.Next() {
				var p int
				var d, app, q, s sql.NullString
				_ = rows.Scan(&p, &d, &app, &q, &s)
				rowsStr += fmt.Sprintf("pid=%d datname=%s app=%s state=%s query=%s\n", p, d.String, app.String, s.String, q.String)
			}
		}
		t.Fatalf("Failed to detect OWPROV dedicated advisory-lock session in pg_stat_activity with application_name='owprov-startup-lock'.\nOWPROV log:\n%s\npg_stat_activity rows:\n%s", string(data), rowsStr)
	}

	t.Logf("Detected OWPROV dedicated PostgreSQL session PID %d with application_name='owprov-startup-lock' while blocker PID %d holds lock. Terminating with pg_terminate_backend...",
		owprovBackendPid, blockerPid)

	var terminated bool
	if err := blockerDB.QueryRow(fmt.Sprintf("SELECT pg_terminate_backend(%d)", owprovBackendPid)).Scan(&terminated); err != nil {
		t.Fatalf("Failed to execute pg_terminate_backend: %v", err)
	}

	// Verify OWPROV logs warning and keeps running rather than exiting immediately
	warnDeadline := time.Now().Add(10 * time.Second)
	foundWarning := false
	for time.Now().Before(warnDeadline) {
		data, err := os.ReadFile(logPath)
		if err == nil {
			logStr := string(data)
			if strings.Contains(logStr, "Dedicated PostgreSQL advisory-lock session failed or interrupted") {
				foundWarning = true
				break
			}
		}
		time.Sleep(100 * time.Millisecond)
	}

	if !foundWarning {
		data, _ := os.ReadFile(logPath)
		t.Fatalf("Expected OWPROV to log advisory-lock session interruption warning. Log:\n%s", string(data))
	}
	t.Log("PASS: OWPROV detected session interruption, logged warning, and continued waiting.")

	// Verify that OWPROV reconnects a NEW dedicated advisory-lock session with a distinct PID while the lock is still blocked
	var reconnectedBackendPid int
	reconnectSessionDeadline := time.Now().Add(10 * time.Second)
	for time.Now().Before(reconnectSessionDeadline) {
		err := blockerDB.QueryRow(
			fmt.Sprintf("SELECT pid FROM pg_stat_activity WHERE datname = '%s' AND pid <> %d AND pid <> %d AND pid <> pg_backend_pid() AND application_name = 'owprov-startup-lock' LIMIT 1",
				tcDB, blockerPid, owprovBackendPid),
		).Scan(&reconnectedBackendPid)
		if err == nil && reconnectedBackendPid > 0 {
			break
		}
		time.Sleep(100 * time.Millisecond)
	}

	if reconnectedBackendPid == 0 {
		t.Fatalf("Failed to detect new reconnected OWPROV dedicated advisory-lock session in pg_stat_activity after terminating PID %d", owprovBackendPid)
	}
	t.Logf("PASS: Verified new dedicated advisory-lock session established with PID %d (previous was %d)", reconnectedBackendPid, owprovBackendPid)

	t.Log("Releasing external blocking lock...")
	var unl bool
	if err := conn.QueryRowContext(context.Background(), "SELECT pg_advisory_unlock("+LockKeyDec+")").Scan(&unl); err != nil || !unl {
		t.Fatalf("Failed to release external blocking lock: %v", err)
	}

	// Verify OWPROV acquires the lock, completes startup, and releases the lock
	startupDeadline := time.Now().Add(25 * time.Second)
	completed := false
	for time.Now().Before(startupDeadline) {
		data, err := os.ReadFile(logPath)
		if err == nil {
			logStr := string(data)
			if strings.Contains(logStr, "PostgreSQL startup advisory lock acquired") &&
				strings.Contains(logStr, "PostgreSQL startup advisory lock released") {
				completed = true
				break
			}
		}
		time.Sleep(300 * time.Millisecond)
	}

	if !completed {
		data, _ := os.ReadFile(logPath)
		t.Fatalf("OWPROV failed to acquire and release startup lock after session recovery. Log:\n%s", string(data))
	}

	t.Log("PASS: OWPROV recovered from interrupted dedicated session, reconnected, acquired lock, and completed startup cleanly.")
}

func TestInventorySerialUniqueIndexStartup(t *testing.T) {
	owprovBin := getOwprovBin()
	if _, err := os.Stat(owprovBin); os.IsNotExist(err) {
		t.Skipf("OWPROV binary not found at %s. Skipping real binary test (set OWPROV_BIN to run).", owprovBin)
	}

	runOwprov := func(t *testing.T, tcDB string, portOffset int, expectSuccess bool) string {
		t.Helper()
		tmpDir, err := os.MkdirTemp("", "owprov_idx_*")
		if err != nil {
			t.Fatalf("Failed to create temp dir: %v", err)
		}
		t.Cleanup(func() { _ = os.RemoveAll(tmpDir) })

		configPath := filepath.Join(tmpDir, "owprov.properties")
		logPath := filepath.Join(tmpDir, "inst.log")
		if err := writeTestConfig(configPath, tcDB, 30, 16100+portOffset, 17100+portOffset, 18100+portOffset); err != nil {
			t.Fatalf("Failed to write config: %v", err)
		}

		ctx, cancel := context.WithTimeout(context.Background(), 45*time.Second)
		defer cancel()

		cmd := exec.CommandContext(ctx, owprovBin, "--file="+configPath)
		logFile, err := os.Create(logPath)
		if err != nil {
			t.Fatalf("Failed to create log file: %v", err)
		}
		cmd.Stdout = logFile
		cmd.Stderr = logFile
		if err := cmd.Start(); err != nil {
			_ = logFile.Close()
			t.Fatalf("Failed to start owprov: %v", err)
		}
		_ = logFile.Close()

		waitDone := make(chan error, 1)
		go func() {
			defer close(waitDone)
			waitDone <- cmd.Wait()
		}()
		defer func() {
			if cmd.Process != nil {
				_ = cmd.Process.Kill()
			}
			<-waitDone
		}()

		if expectSuccess {
			deadline := time.Now().Add(35 * time.Second)
			for time.Now().Before(deadline) {
				select {
				case err, ok := <-waitDone:
					data, _ := os.ReadFile(logPath)
					if ok {
						t.Fatalf("OWPROV exited unexpectedly (%v). Log:\n%s", err, string(data))
					}
					t.Fatalf("OWPROV exited unexpectedly. Log:\n%s", string(data))
				default:
				}
				data, _ := os.ReadFile(logPath)
				if strings.Contains(string(data), "Database startup initialization complete") {
					return string(data)
				}
				time.Sleep(200 * time.Millisecond)
			}
			data, _ := os.ReadFile(logPath)
			t.Fatalf("OWPROV timed out waiting for startup completion. Log:\n%s", string(data))
		}

		select {
		case err := <-waitDone:
			if err == nil {
				data, _ := os.ReadFile(logPath)
				t.Fatalf("Expected OWPROV startup to fail, but it exited 0. Log:\n%s", string(data))
			}
		case <-time.After(35 * time.Second):
			data, _ := os.ReadFile(logPath)
			t.Fatalf("Timed out waiting for OWPROV startup failure. Log:\n%s", string(data))
		}
		data, _ := os.ReadFile(logPath)
		return string(data)
	}

	initInventorySchemaWithoutUniqueIdx := func(t *testing.T, tcDB string, portOffset int) *sql.DB {
		t.Helper()
		runOwprov(t, tcDB, portOffset, true)
		db, err := sql.Open("postgres", getDBConnStr(tcDB))
		if err != nil {
			t.Fatalf("Failed to open DB: %v", err)
		}
		if _, err := db.Exec(`DROP INDEX IF EXISTS inventory_serial_canonical_unique_idx`); err != nil {
			_ = db.Close()
			t.Fatalf("Failed to drop initial unique index: %v", err)
		}
		return db
	}

	t.Run("AutoMigrationMissingIndexAndValidRestart", func(t *testing.T) {
		tcDB := setupTestCaseDB(t, "inv_idx_missing")
		db := initInventorySchemaWithoutUniqueIdx(t, tcDB, 10)
		defer db.Close()

		if _, err := db.Exec(`INSERT INTO inventory (id, name, serialNumber, modified) VALUES ('dev-1', 'dev-1', 'aabbcc112233', 100)`); err != nil {
			t.Fatalf("Failed to seed inventory row: %v", err)
		}

		runOwprov(t, tcDB, 11, true)

		var oidBefore int64
		var isValid, isUnique bool
		if err := db.QueryRow(`SELECT c.oid, i.indisvalid, i.indisunique FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid WHERE c.relname = 'inventory_serial_canonical_unique_idx'`).Scan(&oidBefore, &isValid, &isUnique); err != nil || !isValid || !isUnique {
			t.Fatalf("Expected valid unique index after auto-migration, got valid=%v unique=%v err=%v", isValid, isUnique, err)
		}

		_, dupErr := db.Exec(`INSERT INTO inventory (id, name, serialNumber, modified) VALUES ('dev-2', 'dev-2', 'AABBCC112233', 101)`)
		var pqErr *pq.Error
		if !errors.As(dupErr, &pqErr) || pqErr.Code != "23505" {
			t.Fatalf("Expected PostgreSQL SQLSTATE 23505 on case-insensitive duplicate insert, got: %v", dupErr)
		}

		// Restarting with an already-valid index must succeed without rebuilding it.
		restartLog := runOwprov(t, tcDB, 12, true)
		if strings.Contains(restartLog, "Creating missing PostgreSQL unique index") || strings.Contains(restartLog, "Reindexing invalid") {
			t.Fatalf("Expected valid index not to be migrated or reindexed on restart. Log:\n%s", restartLog)
		}
		var oidAfter int64
		if err := db.QueryRow(`SELECT oid FROM pg_class WHERE relname = 'inventory_serial_canonical_unique_idx'`).Scan(&oidAfter); err != nil || oidAfter != oidBefore {
			t.Fatalf("Expected existing valid index OID %d to remain unchanged, got %d (err=%v)", oidBefore, oidAfter, err)
		}
	})

	t.Run("InvalidIndexRecovery", func(t *testing.T) {
		tcDB := setupTestCaseDB(t, "inv_idx_invalid")
		db := initInventorySchemaWithoutUniqueIdx(t, tcDB, 20)
		defer db.Close()

		if _, err := db.Exec(`INSERT INTO inventory (id, name, serialNumber, modified) VALUES ('dev-1', 'dev-1', 'aabbcc112233', 100), ('dev-2', 'dev-2', 'AABBCC112233', 101)`); err != nil {
			t.Fatalf("Failed to seed duplicate inventory rows: %v", err)
		}
		if _, err := db.Exec(`CREATE UNIQUE INDEX CONCURRENTLY inventory_serial_canonical_unique_idx ON inventory (lower(serialnumber))`); err == nil {
			t.Fatalf("Expected concurrent unique index creation with duplicates to fail and leave invalid index")
		}
		if _, err := db.Exec(`DELETE FROM inventory WHERE id = 'dev-2'`); err != nil {
			t.Fatalf("Failed to remove duplicate row: %v", err)
		}

		logOut := runOwprov(t, tcDB, 21, true)
		if !strings.Contains(logOut, "Reindexing invalid PostgreSQL unique index") {
			t.Fatalf("Expected concurrent reindex log, got:\n%s", logOut)
		}

		var isValid bool
		if err := db.QueryRow(`SELECT i.indisvalid FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid WHERE c.relname = 'inventory_serial_canonical_unique_idx'`).Scan(&isValid); err != nil || !isValid {
			t.Fatalf("Expected recovered index to be valid, got valid=%v err=%v", isValid, err)
		}
	})

	t.Run("ConflictingIndexRejected", func(t *testing.T) {
		tcDB := setupTestCaseDB(t, "inv_idx_conflict")
		db := initInventorySchemaWithoutUniqueIdx(t, tcDB, 30)
		defer db.Close()

		if _, err := db.Exec(`CREATE INDEX inventory_serial_canonical_unique_idx ON inventory (lower(serialnumber))`); err != nil {
			t.Fatalf("Failed to seed conflicting non-unique index: %v", err)
		}

		logOut := runOwprov(t, tcDB, 31, false)
		if !strings.Contains(logOut, "conflicting definition") {
			t.Fatalf("Expected conflicting definition critical log, got:\n%s", logOut)
		}

		var isUnique bool
		if err := db.QueryRow(`SELECT i.indisunique FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid WHERE c.relname = 'inventory_serial_canonical_unique_idx'`).Scan(&isUnique); err != nil || isUnique {
			t.Fatalf("Expected conflicting non-unique index to remain untouched, got unique=%v err=%v", isUnique, err)
		}
	})

	t.Run("DuplicateDataRejected", func(t *testing.T) {
		tcDB := setupTestCaseDB(t, "inv_idx_dup")
		db := initInventorySchemaWithoutUniqueIdx(t, tcDB, 40)
		defer db.Close()

		if _, err := db.Exec(`INSERT INTO inventory (id, name, serialNumber, modified) VALUES ('dev-1', 'dev-1', 'aabbcc112233', 100), ('dev-2', 'dev-2', 'AABBCC112233', 101)`); err != nil {
			t.Fatalf("Failed to seed duplicate rows: %v", err)
		}

		logOut := runOwprov(t, tcDB, 41, false)
		if !strings.Contains(logOut, "duplicate canonical serial number") ||
			!strings.Contains(logOut, "dev-1:aabbcc112233") ||
			!strings.Contains(logOut, "dev-2:AABBCC112233") {
			t.Fatalf("Expected duplicate canonical serial error with conflicting records in log, got:\n%s", logOut)
		}

		var idxCount, rowCount int
		if err := db.QueryRow(`SELECT COUNT(*) FROM pg_class WHERE relname = 'inventory_serial_canonical_unique_idx'`).Scan(&idxCount); err != nil || idxCount != 0 {
			t.Fatalf("Expected no index to be created when duplicates exist, got count=%d err=%v", idxCount, err)
		}
		if err := db.QueryRow(`SELECT COUNT(*) FROM inventory WHERE id IN ('dev-1', 'dev-2')`).Scan(&rowCount); err != nil || rowCount != 2 {
			t.Fatalf("Expected existing duplicate rows to remain untouched, got rowCount=%d err=%v", rowCount, err)
		}
	})

	t.Run("InvalidIndexWithDuplicatesRejected", func(t *testing.T) {
		tcDB := setupTestCaseDB(t, "inv_idx_invalid_dup")
		db := initInventorySchemaWithoutUniqueIdx(t, tcDB, 50)
		defer db.Close()

		if _, err := db.Exec(`INSERT INTO inventory (id, name, serialNumber, modified) VALUES ('dev-1', 'dev-1', 'aabbcc112233', 100), ('dev-2', 'dev-2', 'AABBCC112233', 101)`); err != nil {
			t.Fatalf("Failed to seed duplicate rows: %v", err)
		}
		if _, err := db.Exec(`CREATE UNIQUE INDEX CONCURRENTLY inventory_serial_canonical_unique_idx ON inventory (lower(serialnumber))`); err == nil {
			t.Fatalf("Expected concurrent unique index creation with duplicates to fail and leave invalid index")
		}

		for attempt := 1; attempt <= 2; attempt++ {
			logOut := runOwprov(t, tcDB, 50+attempt, false)
			if !strings.Contains(logOut, "duplicate canonical serial number") ||
				!strings.Contains(logOut, "dev-1:aabbcc112233") ||
				!strings.Contains(logOut, "dev-2:AABBCC112233") {
				t.Fatalf("Attempt %d: expected duplicate conflict details in log, got:\n%s", attempt, logOut)
			}
			if strings.Contains(logOut, "Reindexing invalid") {
				t.Fatalf("Attempt %d: expected reindex to be skipped while duplicates exist, got:\n%s", attempt, logOut)
			}
		}

		var idxCount, rowCount int
		var isValid bool
		if err := db.QueryRow(`SELECT COUNT(*) FROM pg_class WHERE relname LIKE 'inventory_serial_canonical_unique_idx%'`).Scan(&idxCount); err != nil || idxCount != 1 {
			t.Fatalf("Expected no extra temporary invalid indexes across restarts, got count=%d err=%v", idxCount, err)
		}
		if err := db.QueryRow(`SELECT i.indisvalid FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid WHERE c.relname = 'inventory_serial_canonical_unique_idx'`).Scan(&isValid); err != nil || isValid {
			t.Fatalf("Expected original index to remain invalid, got valid=%v err=%v", isValid, err)
		}
		if err := db.QueryRow(`SELECT COUNT(*) FROM inventory WHERE id IN ('dev-1', 'dev-2')`).Scan(&rowCount); err != nil || rowCount != 2 {
			t.Fatalf("Expected existing duplicate rows to remain untouched, got rowCount=%d err=%v", rowCount, err)
		}
	})
}
