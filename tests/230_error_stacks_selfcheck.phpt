--TEST--
Stream errors API: the per-fiber stack self-check passes on this PHP build and is shown in phpinfo()
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
ob_start();
phpinfo(INFO_MODULES);
$info = ob_get_clean();
preg_match('/^per-fiber stream error stacks => (.*)$/m', $info, $m);
var_dump($m[1] ?? null);

// enable() does not warn when the check passed.
set_error_handler(function (int $no, string $str): bool { echo "warning: $str\n"; return true; });
FiberIo\enable(fn ($s, $e, $t) => Fiber::suspend());
FiberIo\disable();
echo "done\n";
?>
--EXPECT--
string(22) "on (self-check passed)"
done
