<?php

/* Stands in for worker/src/do/mysql-bridge.ts so pdo_cfwmysql can be driven without wasm. It is not
 * the worker's translator: it decodes MySQL string escapes the way worker/src/db/sql/literal.ts does,
 * then runs the statement on SQLite. A result here tests the driver's C code, not the translation. */

function pw_encode($value)
{
	return $value;
}

function pw_decode($value)
{
	return $value;
}

function fake_mysql_to_sqlite(string $sql): string
{
	$out = '';
	$n = strlen($sql);
	$i = 0;
	while ($i < $n) {
		if ($sql[$i] !== "'") {
			$out .= $sql[$i++];
			continue;
		}
		$i++;
		$value = '';
		while ($i < $n) {
			$c = $sql[$i];
			if ($c === '\\' && $i + 1 < $n) {
				$e = $sql[$i + 1];
				$value .= match ($e) {
					'0' => "\0",
					'n' => "\n",
					'r' => "\r",
					't' => "\t",
					'b' => "\x08",
					'Z' => "\x1a",
					default => $e,
				};
				$i += 2;
				continue;
			}
			if ($c === "'") {
				if ($i + 1 < $n && $sql[$i + 1] === "'") {
					$value .= "'";
					$i += 2;
					continue;
				}
				break;
			}
			$value .= $c;
			$i++;
		}
		$i++;
		$out .= "'" . str_replace("'", "''", $value) . "'";
	}
	return $out;
}

function fake_run(PDO $db, string $mysql): array
{
	$sql = trim(fake_mysql_to_sqlite($mysql));
	if (preg_match('/^USE\b/i', $sql)) {
		return ['ok' => true, 'kind' => 'none'];
	}
	if (preg_match('/^START TRANSACTION$/i', $sql)) {
		$db->beginTransaction();
		return ['ok' => true, 'kind' => 'none'];
	}
	if (preg_match('/^(COMMIT|ROLLBACK)$/i', $sql)) {
		strcasecmp($sql, 'COMMIT') === 0 ? $db->commit() : $db->rollBack();
		return ['ok' => true, 'kind' => 'none'];
	}
	$stmt = $db->prepare($sql);
	$stmt->execute();
	if ($stmt->columnCount() > 0) {
		$cols = [];
		for ($i = 0; $i < $stmt->columnCount(); $i++) {
			$cols[] = $stmt->getColumnMeta($i)['name'];
		}
		return [
			'ok' => true,
			'kind' => 'rows',
			'columns' => $cols,
			'rows' => array_values($stmt->fetchAll(PDO::FETCH_NUM)),
		];
	}
	return [
		'ok' => true,
		'kind' => 'write',
		'affected' => $stmt->rowCount(),
		'insertId' => (int) $db->lastInsertId(),
	];
}

function fake_bridge(string $json): string
{
	global $fake_db;

	$request = json_decode($json, true);
	try {
		return json_encode(fake_run($fake_db, (string) ($request['sql'] ?? '')));
	} catch (PDOException $e) {
		$missing = str_contains($e->getMessage(), 'no such table');
		return json_encode([
			'ok' => false,
			'errno' => $missing ? 1146 : 1064,
			'sqlstate' => $missing ? '42S02' : '42000',
			'error' => $missing ? "Table doesn't exist" : $e->getMessage(),
		]);
	}
}

function vrzno_env($name)
{
	return $name === 'cfwMysqlExec' ? 'fake_bridge' : null;
}

$fake_db = new PDO('sqlite::memory:', null, null, [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION]);
