package pgngt

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"reflect"
	"strconv"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
)

type request struct {
	kind string
	ctx  context.Context
	sql  string
	args []any
}

type fakeRow struct {
	values []any
	err    error
}

func (row fakeRow) Scan(dest ...any) error {
	if row.err != nil {
		return row.err
	}
	if len(dest) != len(row.values) {
		return fmt.Errorf("scan count: %d != %d", len(dest), len(row.values))
	}
	for i, value := range row.values {
		target := reflect.ValueOf(dest[i]).Elem()
		if value == nil {
			target.SetZero()
		} else {
			target.Set(reflect.ValueOf(value))
		}
	}
	return nil
}

type fakeDB struct {
	calls   []request
	rows    []fakeRow
	execErr error
}

func (db *fakeDB) Exec(ctx context.Context, query string, args ...any) (pgconn.CommandTag, error) {
	db.calls = append(db.calls, request{"exec", ctx, query, args})
	return pgconn.NewCommandTag("CREATE INDEX"), db.execErr
}

func (db *fakeDB) QueryRow(ctx context.Context, query string, args ...any) pgx.Row {
	db.calls = append(db.calls, request{"row", ctx, query, args})
	if len(db.rows) == 0 {
		return fakeRow{err: errors.New("unexpected QueryRow")}
	}
	row := db.rows[0]
	db.rows = db.rows[1:]
	return row
}

func schemaRows(value any) []fakeRow {
	return []fakeRow{{values: []any{"helper schema"}}, {values: []any{value}}}
}

func TestIndexQuotes(t *testing.T) {
	query, err := indexSQL(IndexOptions{
		Table: pgx.Identifier{`odd" schema`, "items.with.dot"}, Column: `v"; --`,
		Name: `ix"; DROP TABLE items; --`, Edges: 12, IfNotExists: true,
	})
	if err != nil {
		t.Fatal(err)
	}
	expected := `CREATE INDEX IF NOT EXISTS "ix""; DROP TABLE items; --" ON "odd"" schema"."items.with.dot" USING ngt ("v""; --" vector_l2_ops) WITH (edge_size_for_creation = 12)`
	if query != expected {
		t.Fatalf("%s != %s", query, expected)
	}
}

func TestIndexDefaults(t *testing.T) {
	query, err := indexSQL(IndexOptions{Table: pgx.Identifier{"a.b"}, Column: "v", Name: "ix"})
	if err != nil {
		t.Fatal(err)
	}
	if query != `CREATE INDEX "ix" ON "a.b" USING ngt ("v" vector_l2_ops) WITH (edge_size_for_creation = 10)` {
		t.Fatal(query)
	}
}

func TestOpClassSelection(t *testing.T) {
	for _, opClass := range []string{"", "vector_l2_ops", "vector_cosine_ops", "vector_l1_ops"} {
		options := IndexOptions{Table: pgx.Identifier{"t"}, Column: "v", Name: "ix", OpClass: opClass}
		query, err := indexSQL(options)
		if err != nil {
			t.Fatal(err)
		}
		expected := `CREATE INDEX "ix" ON "t" USING ngt ("v" vector_l2_ops) WITH (edge_size_for_creation = 10)`
		if opClass != "" && opClass != "vector_l2_ops" {
			expected = `CREATE INDEX "ix" ON "t" USING ngt ("v" ` + opClass + `) WITH (edge_size_for_creation = 10)`
		}
		if query != expected {
			t.Fatalf("%s != %s", query, expected)
		}
	}
}

func TestInvalidOpClass(t *testing.T) {
	for _, opClass := range []string{"vector_ip_ops", "vector_ops", "l2_ops", "vector_l2_ops ", `"vector_l2_ops"`} {
		db := &fakeDB{}
		err := createIndex(context.Background(), db,
			IndexOptions{Table: pgx.Identifier{"t"}, Column: "v", Name: "ix", OpClass: opClass})
		if err == nil || len(db.calls) != 0 {
			t.Fatalf("opClass %q: %v, %#v", opClass, err, db.calls)
		}
	}
}

func TestInvalidEdges(t *testing.T) {
	for _, value := range []int{-1, 1, 201, 4096} {
		db := &fakeDB{}
		err := createIndex(context.Background(), db, IndexOptions{Table: pgx.Identifier{"t"}, Column: "v", Name: "ix", Edges: value})
		if err == nil || len(db.calls) != 0 {
			t.Fatalf("edges %d: %v, %#v", value, err, db.calls)
		}
	}
}

func TestInvalidRelations(t *testing.T) {
	for _, value := range []pgx.Identifier{nil, {}, {""}, {"a\x00b"}, {"a", ""}, {"a", "b", "c"}} {
		if _, err := relation(value); !errors.Is(err, ErrInvalidIdentifier) {
			t.Fatalf("%#v: %v", value, err)
		}
	}
}

func TestInvalidNames(t *testing.T) {
	for _, field := range []string{"name", "column"} {
		for _, value := range []string{"", "a\x00b"} {
			options := IndexOptions{Table: pgx.Identifier{"t"}, Column: "v", Name: "ix"}
			if field == "name" {
				options.Name = value
			} else {
				options.Column = value
			}
			if _, err := indexSQL(options); !errors.Is(err, ErrInvalidIdentifier) {
				t.Fatalf("%s: %v", field, err)
			}
		}
	}
}

func TestCreateExtensions(t *testing.T) {
	ctx := context.WithValue(context.Background(), struct{}{}, "same context")
	db := &fakeDB{rows: []fakeRow{{values: []any{"180006"}}, {values: []any{[]string{"pg_ngt", "vector"}}}}}
	if err := createExtensions(ctx, db); err != nil {
		t.Fatal(err)
	}
	if len(db.calls) != 4 {
		t.Fatal(db.calls)
	}
	if !reflect.DeepEqual(db.calls[1].args, []any{[]string{"vector", "pg_ngt"}}) {
		t.Fatal(db.calls[1].args)
	}
	if db.calls[2].sql != "CREATE EXTENSION IF NOT EXISTS vector" || db.calls[3].sql != "CREATE EXTENSION IF NOT EXISTS pg_ngt" {
		t.Fatal(db.calls)
	}
	for _, call := range db.calls {
		if call.ctx != ctx {
			t.Fatal("context was replaced")
		}
	}
}

func TestUnsupportedPostgresVersion(t *testing.T) {
	for _, version := range []string{"170000", "190000", "invalid"} {
		db := &fakeDB{rows: []fakeRow{{values: []any{version}}}}
		if err := createExtensions(context.Background(), db); !errors.Is(err, ErrUnsupportedPostgresVersion) {
			t.Fatal(err)
		}
		if len(db.calls) != 1 {
			t.Fatal(db.calls)
		}
	}
}

func TestMissingServerFiles(t *testing.T) {
	db := &fakeDB{rows: []fakeRow{{values: []any{"180006"}}, {values: []any{[]string{"vector"}}}}}
	err := createExtensions(context.Background(), db)
	if !errors.Is(err, ErrServerExtensionNotInstalled) || !strings.Contains(err.Error(), "client-only") {
		t.Fatal(err)
	}
	if len(db.calls) != 2 {
		t.Fatal(db.calls)
	}
}

func TestDatabaseErrorsUnchanged(t *testing.T) {
	failure := errors.New("server rejected SQL")
	db := &fakeDB{execErr: failure}
	err := createIndex(context.Background(), db, IndexOptions{Table: pgx.Identifier{"t"}, Column: "v", Name: "ix"})
	if err != failure || len(db.calls) != 1 {
		t.Fatalf("%v: %#v", err, db.calls)
	}
	db = &fakeDB{rows: []fakeRow{{err: failure}}}
	if err := createExtensions(context.Background(), db); err != failure {
		t.Fatal(err)
	}
	db = &fakeDB{rows: []fakeRow{{err: failure}}}
	var result any
	if err := call(context.Background(), db, "ngt_cache_stats", nil, &result); err != failure {
		t.Fatal(err)
	}
}

func TestContextCancellationPropagates(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	db := &fakeDB{rows: []fakeRow{{err: context.Canceled}}}
	if err := createExtensions(ctx, db); err != context.Canceled {
		t.Fatal(err)
	}
	if len(db.calls) != 1 || db.calls[0].ctx != ctx {
		t.Fatal(db.calls)
	}
}

func TestCallQuotesSchemaAndBindsRegclass(t *testing.T) {
	db := &fakeDB{rows: []fakeRow{{values: []any{`helper" schema`}}, {values: []any{int32(2)}}}}
	index := pgx.Identifier{`odd"schema`, "index.name"}
	var result int32
	if err := call(context.Background(), db, "ngt_drop_snapshot", &index, &result); err != nil {
		t.Fatal(err)
	}
	if result != 2 || db.calls[1].sql != `SELECT "helper"" schema"."ngt_drop_snapshot"($1::pg_catalog.regclass)` {
		t.Fatal(result, db.calls)
	}
	if !reflect.DeepEqual(db.calls[1].args, []any{`"odd""schema"."index.name"`}) {
		t.Fatal(db.calls[1].args)
	}
}

func TestInvalidSnapshotIdentifier(t *testing.T) {
	db := &fakeDB{}
	if _, err := publishSnapshot(context.Background(), db, nil); !errors.Is(err, ErrInvalidIdentifier) {
		t.Fatal(err)
	}
	if len(db.calls) != 0 {
		t.Fatal(db.calls)
	}
}

func TestMissingEnabledExtension(t *testing.T) {
	db := &fakeDB{rows: []fakeRow{{err: pgx.ErrNoRows}}}
	_, err := cacheStats(context.Background(), db)
	if !errors.Is(err, ErrServerExtensionNotInstalled) || len(db.calls) != 1 {
		t.Fatal(err, db.calls)
	}
}

func TestSnapshotUint64(t *testing.T) {
	db := &fakeDB{rows: schemaRows([]byte(`{"generation":18446744073709551615,"live_objects":1,"max_id":20000,"directory":"/server/cache"}`))}
	info, err := publishSnapshot(context.Background(), db, pgx.Identifier{"ix"})
	if err != nil {
		t.Fatal(err)
	}
	if info.Generation != ^uint64(0) || info.LiveObjects != 1 || info.MaxID != 20000 || info.Directory != "/server/cache" {
		t.Fatal(info)
	}
}

func TestSnapshotDecodeFailure(t *testing.T) {
	for _, value := range []string{`{`, `{"generation":18446744073709551616}`, `{"generation":1.5}`} {
		db := &fakeDB{rows: schemaRows([]byte(value))}
		if _, err := publishSnapshot(context.Background(), db, pgx.Identifier{"ix"}); err == nil {
			t.Fatal(value)
		}
	}
}

func TestGCStats(t *testing.T) {
	db := &fakeDB{rows: schemaRows([]byte(`{"keys_removed":1,"versions_removed":2,"temporary_files_removed":3,"databases_removed":4,"skipped":5,"errors":0}`))}
	result, err := gcSnapshots(context.Background(), db)
	if err != nil {
		t.Fatal(err)
	}
	if result != (GCStats{1, 2, 3, 4, 5, 0}) {
		t.Fatal(result)
	}
	if db.calls[1].sql != `SELECT "helper schema"."ngt_gc_snapshots"()` || len(db.calls[1].args) != 0 {
		t.Fatal(db.calls)
	}
}

func TestCacheNumbersStayExact(t *testing.T) {
	db := &fakeDB{rows: schemaRows([]byte(`{"builds":18446744073709551615,"future":"value"}`))}
	stats, err := cacheStats(context.Background(), db)
	if err != nil {
		t.Fatal(err)
	}
	value, ok := stats["builds"].(json.Number)
	if !ok || value.String() != "18446744073709551615" || stats["future"] != "value" {
		t.Fatal(stats)
	}
	integer, err := strconv.ParseUint(value.String(), 10, 64)
	if err != nil || integer != ^uint64(0) {
		t.Fatal(integer, err)
	}
}

func TestMalformedStatistics(t *testing.T) {
	for _, value := range []string{"null", "[]", "1", "{", "{} {}", "{} trailing"} {
		if _, err := decodeStats([]byte(value)); err == nil {
			t.Fatalf("accepted %s", value)
		}
	}
}

func TestNilConnections(t *testing.T) {
	ctx := context.Background()
	checks := []func() error{
		func() error { return RegisterTypes(ctx, nil) },
		func() error { return CreateExtensions(ctx, nil) },
		func() error { return CreateIndex(ctx, nil, IndexOptions{}) },
		func() error { _, err := PublishSnapshot(ctx, nil, nil); return err },
		func() error { _, err := DropSnapshot(ctx, nil, nil); return err },
		func() error { _, err := GCSnapshots(ctx, nil); return err },
		func() error { _, err := CacheStats(ctx, nil); return err },
		func() error { return ClearCache(ctx, nil) },
	}
	for i, check := range checks {
		if err := check(); !errors.Is(err, ErrNilConnection) {
			t.Fatalf("check %d: %v", i, err)
		}
	}
}
