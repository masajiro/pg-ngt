// Package pgngt provides client-only SQL helpers for the pg_ngt PostgreSQL
// extension, using pgx v5 and pgvector-go's existing public type registration.
// It never installs server files, connects, commits, rolls back, or closes a
// connection. PostgreSQL 18 and server extension files are separately required.
//
// The module path github.com/masajiro/pg-ngt/go is served by the Go module
// proxy from the public repository; version-pinned use requires a go/-prefixed
// tag such as go/v0.1.0. A local go.mod replace directive consumes the local
// sources or an extracted distribution archive instead.
package pgngt

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"strconv"
	"strings"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	pgxvector "github.com/pgvector/pgvector-go/pgx"
)

const Version = "0.0.0"

var (
	ErrNilConnection               = errors.New("pgngt: connection must not be nil")
	ErrInvalidIdentifier           = errors.New("pgngt: expected a nonempty SQL identifier without NUL")
	ErrServerExtensionNotInstalled = errors.New("pgngt: server extension is not available")
	ErrUnsupportedPostgresVersion  = errors.New("pgngt: PostgreSQL 18 is required")
)

// IndexOptions describes an NGT index. A one-element Table is one identifier
// (including literal dots); two elements mean schema, name.
type IndexOptions struct {
	Table       pgx.Identifier
	Column      string
	Name        string // Unqualified; PostgreSQL places the index in the table schema.
	Edges       int    // Zero uses the default 10; otherwise must be between 2 and 200.
	OpClass     string // Empty uses vector_l2_ops; see supportedOperatorClasses.
	IfNotExists bool   // Does not verify the definition of an existing index.
}

// Operator classes the server extension derives NGT metrics from. Any other
// operator class is rejected when the server builds the index.
var supportedOperatorClasses = map[string]bool{
	"vector_l2_ops":     true,
	"vector_cosine_ops": true,
	"vector_l1_ops":     true,
}

// SnapshotInfo is the metadata returned by a successful publication request.
type SnapshotInfo struct {
	Generation  uint64 `json:"generation"`
	LiveObjects uint64 `json:"live_objects"`
	MaxID       uint64 `json:"max_id"`
	Directory   string `json:"directory"`
}

// GCStats contains counters for one explicit snapshot garbage-collection run.
type GCStats struct {
	KeysRemoved           uint64 `json:"keys_removed"`
	VersionsRemoved       uint64 `json:"versions_removed"`
	TemporaryFilesRemoved uint64 `json:"temporary_files_removed"`
	DatabasesRemoved      uint64 `json:"databases_removed"`
	Skipped               uint64 `json:"skipped"`
	Errors                uint64 `json:"errors"`
}

// Stats preserves JSON numbers as json.Number, never float64. Unknown future
// nonnumeric fields are retained. Use strconv.ParseUint for full uint64 values.
type Stats map[string]any

// Keep SQL logic testable without exposing a pool-compatible public interface.
// Public helpers require a specific *pgx.Conn, not a pgxpool.Pool.
type database interface {
	Exec(context.Context, string, ...any) (pgconn.CommandTag, error)
	QueryRow(context.Context, string, ...any) pgx.Row
}

// RegisterTypes delegates to pgvector-go; call once on each connected pgx.Conn.
// This function can also be used as pgxpool.Config.AfterConnect.
func RegisterTypes(ctx context.Context, conn *pgx.Conn) error {
	if conn == nil {
		return ErrNilConnection
	}
	return pgxvector.RegisterTypes(ctx, conn)
}

// CreateExtensions only runs CREATE EXTENSION after checking PG18 and server
// files. It does not install files, upgrade extensions, or create a transaction.
func CreateExtensions(ctx context.Context, conn *pgx.Conn) error {
	if conn == nil {
		return ErrNilConnection
	}
	return createExtensions(ctx, conn)
}

func createExtensions(ctx context.Context, db database) error {
	var text string
	if err := db.QueryRow(ctx, "SHOW server_version_num").Scan(&text); err != nil {
		return err
	}
	version, err := strconv.Atoi(text)
	if err != nil || version < 180000 || version >= 190000 {
		return fmt.Errorf("%w (received %q)", ErrUnsupportedPostgresVersion, text)
	}
	var available []string
	err = db.QueryRow(ctx,
		"SELECT COALESCE(array_agg(name::text ORDER BY name), ARRAY[]::text[]) "+
			"FROM pg_catalog.pg_available_extensions WHERE name = ANY($1::text[])",
		[]string{"vector", "pg_ngt"},
	).Scan(&available)
	if err != nil {
		return err
	}
	names := make(map[string]bool, len(available))
	for _, name := range available {
		names[name] = true
	}
	var missing []string
	for _, name := range []string{"pg_ngt", "vector"} {
		if !names[name] {
			missing = append(missing, name)
		}
	}
	if len(missing) != 0 {
		return fmt.Errorf("%w: missing server files for %s; the Go module is client-only, like pgvector-go; ask the server administrator to install these extensions on the database host",
			ErrServerExtensionNotInstalled, strings.Join(missing, ", "))
	}
	if _, err := db.Exec(ctx, "CREATE EXTENSION IF NOT EXISTS vector"); err != nil {
		return err
	}
	_, err = db.Exec(ctx, "CREATE EXTENSION IF NOT EXISTS pg_ngt")
	return err
}

func identifier(value string) (string, error) {
	if value == "" || strings.ContainsRune(value, 0) {
		return "", ErrInvalidIdentifier
	}
	return pgx.Identifier{value}.Sanitize(), nil
}

func relation(value pgx.Identifier) (string, error) {
	if len(value) != 1 && len(value) != 2 {
		return "", fmt.Errorf("%w: use one name or a schema/name pair", ErrInvalidIdentifier)
	}
	for _, part := range value {
		if _, err := identifier(part); err != nil {
			return "", err
		}
	}
	return value.Sanitize(), nil
}

func indexSQL(options IndexOptions) (string, error) {
	edges := options.Edges
	if edges == 0 {
		edges = 10
	}
	if edges < 2 || edges > 200 {
		return "", errors.New("pgngt: edges must be 0 (default) or between 2 and 200")
	}
	opClass := options.OpClass
	if opClass == "" {
		opClass = "vector_l2_ops"
	}
	if !supportedOperatorClasses[opClass] {
		return "", errors.New("pgngt: OpClass must be vector_l2_ops, vector_cosine_ops or vector_l1_ops")
	}
	name, err := identifier(options.Name)
	if err != nil {
		return "", fmt.Errorf("index name: %w", err)
	}
	table, err := relation(options.Table)
	if err != nil {
		return "", fmt.Errorf("table: %w", err)
	}
	column, err := identifier(options.Column)
	if err != nil {
		return "", fmt.Errorf("column: %w", err)
	}
	modifier := ""
	if options.IfNotExists {
		modifier = "IF NOT EXISTS "
	}
	return "CREATE INDEX " + modifier + name + " ON " + table + " USING ngt (" + column +
		" " + opClass + ") WITH (edge_size_for_creation = " + strconv.Itoa(edges) + ")", nil
}

// CreateIndex creates an NGT index on the supplied connection. OpClass selects
// the metric: vector_l2_ops (default), vector_cosine_ops or vector_l1_ops.
func CreateIndex(ctx context.Context, conn *pgx.Conn, options IndexOptions) error {
	if conn == nil {
		return ErrNilConnection
	}
	return createIndex(ctx, conn, options)
}

func createIndex(ctx context.Context, db database, options IndexOptions) error {
	statement, err := indexSQL(options)
	if err != nil {
		return err
	}
	_, err = db.Exec(ctx, statement)
	return err
}

func call(ctx context.Context, db database, function string, index *pgx.Identifier, dest any) error {
	var args []any
	if index != nil {
		value, err := relation(*index)
		if err != nil {
			return err
		}
		args = []any{value}
	}
	var schema string
	err := db.QueryRow(ctx, "SELECT n.nspname FROM pg_catalog.pg_extension e "+
		"JOIN pg_catalog.pg_namespace n ON n.oid=e.extnamespace WHERE e.extname='pg_ngt'").Scan(&schema)
	if errors.Is(err, pgx.ErrNoRows) {
		return fmt.Errorf("%w: pg_ngt is not enabled in this database; run CreateExtensions with administrator privileges after installing the server files", ErrServerExtensionNotInstalled)
	}
	if err != nil {
		return err
	}
	if _, err := identifier(schema); err != nil {
		return err
	}
	name := pgx.Identifier{schema, function}.Sanitize()
	statement := "SELECT " + name + "()"
	if index != nil {
		statement = "SELECT " + name + "($1::pg_catalog.regclass)"
	}
	return db.QueryRow(ctx, statement, args...).Scan(dest)
}

// PublishSnapshot changes derived server files; SQL ROLLBACK cannot undo them.
func PublishSnapshot(ctx context.Context, conn *pgx.Conn, index pgx.Identifier) (SnapshotInfo, error) {
	if conn == nil {
		return SnapshotInfo{}, ErrNilConnection
	}
	return publishSnapshot(ctx, conn, index)
}

func publishSnapshot(ctx context.Context, db database, index pgx.Identifier) (SnapshotInfo, error) {
	var result SnapshotInfo
	var data []byte
	if err := call(ctx, db, "ngt_publish_snapshot", &index, &data); err != nil {
		return result, err
	}
	err := json.Unmarshal(data, &result)
	return result, err
}

// DropSnapshot removes saved directories, not rows or existing private graphs.
func DropSnapshot(ctx context.Context, conn *pgx.Conn, index pgx.Identifier) (int32, error) {
	if conn == nil {
		return 0, ErrNilConnection
	}
	var count int32
	err := call(ctx, conn, "ngt_drop_snapshot", &index, &count)
	return count, err
}

// GCSnapshots requires the server's snapshot GC function and superuser privileges.
func GCSnapshots(ctx context.Context, conn *pgx.Conn) (GCStats, error) {
	if conn == nil {
		return GCStats{}, ErrNilConnection
	}
	return gcSnapshots(ctx, conn)
}

func gcSnapshots(ctx context.Context, db database) (GCStats, error) {
	var result GCStats
	var data []byte
	if err := call(ctx, db, "ngt_gc_snapshots", nil, &data); err != nil {
		return result, err
	}
	err := json.Unmarshal(data, &result)
	return result, err
}

// CacheStats returns this connection's diagnostic counters, preserving numbers.
func CacheStats(ctx context.Context, conn *pgx.Conn) (Stats, error) {
	if conn == nil {
		return nil, ErrNilConnection
	}
	return cacheStats(ctx, conn)
}

func cacheStats(ctx context.Context, db database) (Stats, error) {
	var data []byte
	if err := call(ctx, db, "ngt_cache_stats", nil, &data); err != nil {
		return nil, err
	}
	return decodeStats(data)
}

func decodeStats(data []byte) (Stats, error) {
	var result Stats
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.UseNumber()
	if err := decoder.Decode(&result); err != nil {
		return nil, err
	}
	if result == nil {
		return nil, errors.New("pgngt: expected a JSON object for cache statistics")
	}
	var extra any
	if err := decoder.Decode(&extra); !errors.Is(err, io.EOF) {
		return nil, errors.New("pgngt: unexpected trailing data in cache statistics")
	}
	return result, nil
}

// ClearCache clears only this connection's idle graphs, not saved files.
func ClearCache(ctx context.Context, conn *pgx.Conn) error {
	if conn == nil {
		return ErrNilConnection
	}
	var ignored any
	return call(ctx, conn, "ngt_clear_cache", nil, &ignored)
}
