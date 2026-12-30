<?php

/* Stands in for the Durable Object bridges so pdo_cfwsqlite and pdo_cfwpgsql run without a worker:
 * cfwSqlExec and cfwSqlTxn follow worker/durabledb/src/do-sqlite.ts (the object refuses BEGIN and
 * COMMIT as SQL, and cfwSqlTxn replays a held list in one transaction), and cfwPgExec answers in the
 * PgReply shape of worker/src/db/sql/pg/pg-run.ts. Each stand-in runs on native PDO SQLite, so a
 * result here tests the driver's C code, not the object. */

function pw_encode($value)
{
	return $value;
}

function pw_decode($value)
{
	return $value;
}

function vrzno_env($name)
{
	return match ($name) {
		'cfwSqlExec' => 'fake_sql_exec',
		'cfwSqlTxn' => 'fake_sql_txn',
		'cfwPgExec' => 'fake_pg_exec',
		default => null,
	};
}

$GLOBALS['fake_sql_db'] = new PDO('sqlite::memory:', null, null, [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION]);
$GLOBALS['fake_pg_db'] = new PDO('sqlite::memory:', null, null, [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION]);

function fake_run_one(PDO $db, string $sql, array $params): array
{
	if (preg_match('/^\s*(begin|commit|rollback)\b/i', $sql)) {
		throw new RuntimeException('please use transactionSync instead of BEGIN, COMMIT or ROLLBACK');
	}
	$st = $db->prepare($sql);
	$st->execute(array_values($params));
	$columns = [];
	for ($i = 0; $i < $st->columnCount(); $i++) {
		$columns[] = $st->getColumnMeta($i)['name'];
	}
	$values = $columns ? $st->fetchAll(PDO::FETCH_NUM) : [];
	$rows = array_map(fn($v) => array_combine($columns, $v), $values);
	return [
		'columns' => $columns,
		'values' => $values,
		'rows' => $rows,
		'rowsRead' => count($values),
		'rowsWritten' => $st->rowCount(),
		'lastInsertRowid' => (int) $db->lastInsertId(),
		'changes' => $st->rowCount(),
	];
}

function fake_sql_exec(string $json): string
{
	$req = json_decode($json, true);
	try {
		return json_encode(['ok' => true] + fake_run_one($GLOBALS['fake_sql_db'], $req['sql'], $req['params'] ?? []));
	} catch (Throwable $e) {
		return json_encode(['ok' => false, 'error' => $e->getMessage()]);
	}
}

function fake_sql_txn(string $json): string
{
	$req = json_decode($json, true);
	$db = $GLOBALS['fake_sql_db'];
	$results = [];
	$read = null;
	$db->beginTransaction();
	try {
		foreach ($req['statements'] ?? [] as $st) {
			$results[] = fake_run_one($db, $st['sql'], $st['params'] ?? []);
		}
		if (!empty($req['read'])) {
			$read = fake_run_one($db, $req['read']['sql'], $req['read']['params'] ?? []);
		}
		if (($req['commit'] ?? true) === false) {
			$db->rollBack();
		}
		else {
			$db->commit();
		}
		return json_encode(['ok' => true, 'results' => $results, 'readResult' => $read]);
	} catch (Throwable $e) {
		$db->rollBack();
		return json_encode(['ok' => false, 'error' => $e->getMessage()]);
	}
}

function fake_pg_exec(string $json): string
{
	$req = json_decode($json, true);
	$db = $GLOBALS['fake_pg_db'];
	$sql = trim($req['sql']);
	$params = array_values($req['params'] ?? []);
	if (preg_match('/^(begin|commit|rollback)$/i', $sql, $m)) {
		$db->exec(strtoupper($m[1]) === 'BEGIN' ? 'BEGIN' : strtoupper($m[1]));
		return json_encode(['ok' => true, 'tag' => strtoupper($m[1]), 'columns' => [], 'rows' => [], 'classes' => []]);
	}
	try {
		$st = $db->prepare($sql);
		$st->execute($params);
		$columns = [];
		$rows = [];
		if ($st->columnCount() > 0) {
			for ($i = 0; $i < $st->columnCount(); $i++) {
				$columns[] = ['name' => $st->getColumnMeta($i)['name'], 'oid' => 25];
			}
			foreach ($st->fetchAll(PDO::FETCH_NUM) as $row) {
				$rows[] = array_map(fn($v) => $v === null ? null : (string) $v, $row);
			}
			$tag = 'SELECT ' . count($rows);
		}
		else {
			$verb = strtoupper(strtok($sql, ' '));
			$tag = $verb === 'INSERT' ? 'INSERT 0 ' . $st->rowCount() : $verb . ' ' . $st->rowCount();
		}
		return json_encode(['ok' => true, 'tag' => $tag, 'columns' => $columns, 'rows' => $rows, 'classes' => []]);
	} catch (PDOException $e) {
		return json_encode([
			'ok' => false,
			'severity' => 'ERROR',
			'sqlstate' => $e->errorInfo[0] ?? 'HY000',
			'message' => $e->getMessage(),
			'classes' => [],
		]);
	}
}
