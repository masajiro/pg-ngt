//go:build integration

package pgngt_test

import (
	"context"
	"encoding/json"
	"errors"
	"math"
	"os"
	"reflect"
	"strconv"
	"testing"
	"time"

	"github.com/masajiro/pg-ngt/go"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
	pgvector "github.com/pgvector/pgvector-go"
)

func must(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

func count(t *testing.T, stats pgngt.Stats, key string) uint64 {
	t.Helper()
	value, ok := stats[key].(json.Number)
	if !ok {
		t.Fatalf("%s is not json.Number: %#v", key, stats[key])
	}
	result, err := strconv.ParseUint(value.String(), 10, 64)
	must(t, err)
	return result
}

func TestIntegration(t *testing.T) {
	if os.Getenv("PGNGT_GO_INTEGRATION") != "1" {
		t.Skip("only enable via scripts/test-local.sh's disposable cluster")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	conn, err := pgx.Connect(ctx, "")
	must(t, err)
	defer conn.Close(context.Background())
	must(t, pgngt.CreateExtensions(ctx, conn))
	must(t, pgngt.RegisterTypes(ctx, conn))
	schema := `go "client"; schema`
	table := "items.with.dot"
	column := `embedding"value`
	index := `nearest"; index`
	relation := pgx.Identifier{schema, table}.Sanitize()
	vector := pgx.Identifier{column}.Sanitize()
	options := pgngt.IndexOptions{Table: pgx.Identifier{schema, table}, Column: column, Name: index, Edges: 12}
	tx, err := conn.Begin(ctx)
	must(t, err)
	_, err = conn.Exec(ctx, "CREATE SCHEMA "+pgx.Identifier{schema}.Sanitize())
	must(t, err)
	_, err = conn.Exec(ctx, "CREATE TABLE "+relation+" (id integer, "+vector+" vector(3))")
	must(t, err)
	_, err = conn.Exec(ctx, "INSERT INTO "+relation+" SELECT i, ARRAY[i,0,0]::vector FROM generate_series(1,300) i")
	must(t, err)
	must(t, pgngt.CreateIndex(ctx, conn, options))
	observer, err := pgx.Connect(ctx, "")
	must(t, err)
	var found int64
	err = observer.QueryRow(ctx, "SELECT count(*) FROM pg_namespace WHERE nspname=$1", schema).Scan(&found)
	observer.Close(ctx)
	must(t, err)
	if found != 0 {
		t.Fatal("helper committed our transaction")
	}
	must(t, tx.Commit(ctx))
	tx, err = conn.Begin(ctx)
	must(t, err)
	rolledBack := options
	rolledBack.Name = "go_rolled_back"
	must(t, pgngt.CreateIndex(ctx, tx.Conn(), rolledBack))
	must(t, tx.Rollback(ctx))
	must(t, conn.QueryRow(ctx, "SELECT count(*) FROM pg_class WHERE relname='go_rolled_back'").Scan(&found))
	if found != 0 {
		t.Fatal("helper escaped caller rollback")
	}
	tx, err = conn.Begin(ctx)
	must(t, err)
	err = pgngt.CreateIndex(ctx, conn, options)
	var pgerr *pgconn.PgError
	if !errors.As(err, &pgerr) || pgerr.Code != "42P07" {
		t.Fatalf("expected duplicate relation, got %v", err)
	}
	_, err = conn.Exec(ctx, "SELECT 1")
	if !errors.As(err, &pgerr) || pgerr.Code != "25P02" {
		t.Fatalf("helper hid/reset transaction error: %v", err)
	}
	must(t, tx.Rollback(ctx))
	_, err = conn.Exec(ctx, "SET enable_seqscan=off")
	must(t, err)
	query := pgvector.NewVector([]float32{0, 0, 0})
	statement := "SELECT id, " + vector + " <-> $1::vector AS distance FROM " + relation + " ORDER BY " + vector + " <-> $1::vector LIMIT $2"
	rows, err := conn.Query(ctx, statement, query, 3)
	must(t, err)
	ids := []int{}
	for rows.Next() {
		var id int
		var distance float64
		must(t, rows.Scan(&id, &distance))
		if distance != float64(id) {
			t.Fatalf("%d: %f", id, distance)
		}
		ids = append(ids, id)
	}
	err = rows.Err()
	rows.Close()
	must(t, err)
	if !reflect.DeepEqual(ids, []int{1, 2, 3}) {
		t.Fatal(ids)
	}
	var raw []byte
	must(t, conn.QueryRow(ctx, "EXPLAIN (FORMAT JSON) "+statement, query, 3).Scan(&raw))
	var plan []struct {
		Plan struct {
			Plans []struct {
				IndexName string `json:"Index Name"`
			}
		}
	}
	must(t, json.Unmarshal(raw, &plan))
	if plan[0].Plan.Plans[0].IndexName != index {
		t.Fatal(string(raw))
	}
	var value pgvector.Vector
	must(t, conn.QueryRow(ctx, "SELECT $1::vector", pgvector.NewVector([]float32{1, 2, 3})).Scan(&value))
	if !reflect.DeepEqual(value.Slice(), []float32{1, 2, 3}) {
		t.Fatal(value)
	}

	// OpClass selects the metric; cosine orders by angle on this dedicated table.
	metricTable := "directions"
	metricRelation := pgx.Identifier{schema, metricTable}.Sanitize()
	cosineIndex := "go cosine directions"
	_, err = conn.Exec(ctx, "CREATE TABLE "+metricRelation+" (id integer, "+vector+" vector(3))")
	must(t, err)
	_, err = conn.Exec(ctx, "INSERT INTO "+metricRelation+" VALUES "+
		"(1, '[100,0,0]'), (2, '[0,1,0]'), (3, '[-4,0,0]'), (4, '[2.5,1.5,0]')")
	must(t, err)
	cosineOptions := options
	cosineOptions.Table = pgx.Identifier{schema, metricTable}
	cosineOptions.Name = cosineIndex
	cosineOptions.Edges = 0
	cosineOptions.OpClass = "vector_cosine_ops"
	must(t, pgngt.CreateIndex(ctx, conn, cosineOptions))
	direction := pgvector.NewVector([]float32{1, 0, 0})
	cosine := "SELECT id, " + vector + " <=> $1::vector AS distance FROM " + metricRelation +
		" ORDER BY " + vector + " <=> $1::vector LIMIT $2"
	metricRows, err := conn.Query(ctx, cosine, direction, 4)
	must(t, err)
	metricIDs := []int{}
	metricDistances := []float64{}
	for metricRows.Next() {
		var id int
		var distance float64
		must(t, metricRows.Scan(&id, &distance))
		metricIDs = append(metricIDs, id)
		metricDistances = append(metricDistances, distance)
	}
	must(t, metricRows.Err())
	metricRows.Close()
	if !reflect.DeepEqual(metricIDs, []int{1, 4, 2, 3}) {
		t.Fatal(metricIDs, metricDistances)
	}
	if metricDistances[0] != 0 || math.Abs(metricDistances[2]-1) > 1e-9 || math.Abs(metricDistances[3]-2) > 1e-9 {
		t.Fatal(metricDistances)
	}
	expectedCosine := 1 - 2.5/math.Sqrt(8.5)
	if math.Abs(metricDistances[1]-expectedCosine) > 1e-6 {
		t.Fatal(metricDistances)
	}
	must(t, conn.QueryRow(ctx, "EXPLAIN (FORMAT JSON) "+cosine, direction, 4).Scan(&raw))
	must(t, json.Unmarshal(raw, &plan))
	if plan[0].Plan.Plans[0].IndexName != cosineIndex {
		t.Fatal(string(raw))
	}
	_, err = conn.Exec(ctx, "DROP TABLE "+metricRelation)
	must(t, err)

	_, err = conn.Exec(ctx, "CREATE FUNCTION "+pgx.Identifier{schema, "ngt_cache_stats"}.Sanitize()+
		`() RETURNS jsonb LANGUAGE SQL AS $$ SELECT '{"shadow":true}'::jsonb $$`)
	must(t, err)
	_, err = conn.Exec(ctx, "SET search_path TO "+pgx.Identifier{schema}.Sanitize()+", public")
	must(t, err)
	info, err := pgngt.PublishSnapshot(ctx, conn, pgx.Identifier{schema, index})
	must(t, err)
	if info.LiveObjects != 300 {
		t.Fatal(info)
	}
	before, err := pgngt.CacheStats(ctx, conn)
	must(t, err)
	if count(t, before, "cached_vectors") != 300 || before["shadow"] != nil {
		t.Fatal(before)
	}
	must(t, pgngt.ClearCache(ctx, conn))
	var id int
	var distance float64
	must(t, conn.QueryRow(ctx, statement, query, 1).Scan(&id, &distance))
	if id != 1 || distance != 1 {
		t.Fatal(id, distance)
	}
	after, err := pgngt.CacheStats(ctx, conn)
	must(t, err)
	if count(t, after, "snapshot_loads") != count(t, before, "snapshot_loads")+1 || count(t, after, "builds") != count(t, before, "builds") {
		t.Fatal(before, after)
	}
	removed, err := pgngt.DropSnapshot(ctx, conn, pgx.Identifier{schema, index})
	must(t, err)
	if removed < 1 {
		t.Fatal(removed)
	}
	gc, err := pgngt.GCSnapshots(ctx, conn)
	must(t, err)
	if gc.Errors != 0 {
		t.Fatal(gc)
	}
	_, err = conn.Exec(ctx, "CREATE ROLE go_client_reader")
	must(t, err)
	_, err = conn.Exec(ctx, "SET ROLE go_client_reader")
	must(t, err)
	_, err = pgngt.CacheStats(ctx, conn)
	if !errors.As(err, &pgerr) || pgerr.Code != "42501" {
		t.Fatalf("permission was bypassed: %v", err)
	}
	_, err = pgngt.GCSnapshots(ctx, conn)
	if !errors.As(err, &pgerr) || pgerr.Code != "42501" {
		t.Fatalf("GC permission was bypassed: %v", err)
	}
	_, err = conn.Exec(ctx, "RESET ROLE; DROP ROLE go_client_reader")
	must(t, err)
	poolConfig, err := pgxpool.ParseConfig("")
	must(t, err)
	poolConfig.MaxConns = 1
	poolConfig.AfterConnect = pgngt.RegisterTypes
	pool, err := pgxpool.NewWithConfig(ctx, poolConfig)
	must(t, err)
	func() {
		defer pool.Close()
		acquired, err := pool.Acquire(ctx)
		must(t, err)
		defer acquired.Release()
		_, err = pgngt.CacheStats(ctx, acquired.Conn())
		must(t, err)
		must(t, acquired.QueryRow(ctx, "SELECT $1::vector", pgvector.NewVector([]float32{1, 2, 3})).Scan(&value))
		if !reflect.DeepEqual(value.Slice(), []float32{1, 2, 3}) || pool.Stat().AcquiredConns() != 1 {
			t.Fatal(value, pool.Stat())
		}
	}()
	_, err = conn.Exec(ctx, "DROP SCHEMA "+pgx.Identifier{schema}.Sanitize()+" CASCADE")
	must(t, err)
	_, err = conn.Exec(ctx, "CREATE DATABASE go_client_bootstrap")
	must(t, err)
	func() {
		defer func() { _, err := conn.Exec(ctx, "DROP DATABASE go_client_bootstrap"); must(t, err) }()
		config, err := pgx.ParseConfig("")
		must(t, err)
		config.Database = "go_client_bootstrap"
		fresh, err := pgx.ConnectConfig(ctx, config)
		must(t, err)
		defer fresh.Close(context.Background())
		must(t, pgngt.CreateExtensions(ctx, fresh))
		must(t, pgngt.RegisterTypes(ctx, fresh))
		must(t, fresh.QueryRow(ctx, "SELECT $1::vector", pgvector.NewVector([]float32{1, 2, 3})).Scan(&value))
		if !reflect.DeepEqual(value.Slice(), []float32{1, 2, 3}) {
			t.Fatal(value)
		}
	}()
	canceled, stop := context.WithCancel(ctx)
	stop()
	_, err = pgngt.CacheStats(canceled, conn)
	if !errors.Is(err, context.Canceled) {
		t.Fatalf("cancellation was lost: %v", err)
	}
	t.Log("Go client tests passed (adapters, quoted NGT index/plan, transactions/errors, exact JSON counters, snapshot reuse, search_path, permissions, pool clients, fresh-DB bootstrap, cancellation).")
}
