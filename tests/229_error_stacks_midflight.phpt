--TEST--
Stream errors API: enable() while fibers are already suspended inside stream calls leaves every fiber its own operations
--EXTENSIONS--
fiberio
--SKIPIF--
<?php if (PHP_ZTS) die('skip NTS only'); ?>
--FILE--
<?php
$names = [];
set_error_handler(function (int $no, string $str) use (&$names): bool {
    $f = Fiber::getCurrent();
    echo '  [', $f === null ? 'main' : $names[spl_object_id($f)], "] $str\n";
    return true;
});

// A userland stream wrapper whose read suspends the fiber in the middle of
// fread(), then raises a stream error (a failed fopen) after the resume.
final class SuspendingWrapper
{
    public $context;
    private string $tag;

    public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
    {
        $this->tag = substr($path, 5);
        return true;
    }

    public function stream_read(int $count): string
    {
        Fiber::suspend();
        fopen('/nonexistent/' . $this->tag, 'r');
        return 'x';
    }

    public function stream_eof(): bool
    {
        return true;
    }
}
stream_wrapper_register('cw', SuspendingWrapper::class);

function start(string $name, array &$names): Fiber
{
    $f = new Fiber(fn () => fread(fopen("cw://$name", 'r'), 1));
    $names[spl_object_id($f)] = $name;
    $f->start();
    return $f;
}

// A and B are suspended inside fread() before the hook is enabled.
$a = start('A', $names);
$b = start('B', $names);
FiberIo\enable(fn ($s, $e, $t) => Fiber::suspend());
echo "enabled while A and B are suspended in fread()\n";
$a->resume();
$b->resume();

// Nothing may be left behind: errors in main and in a new fiber are
// reported where they are raised, each exactly once.
fopen('/nonexistent/main-after', 'r');
$c = start('C', $names);
$c->resume();
FiberIo\disable();

// A disable()/enable() cycle around a fiber already suspended in a stream
// call, 1100 times: without the swap running while the hook is off, each
// cycle left one operation behind on the stack until PHP's depth limit of
// 1000 made every stream call warn.
for ($i = 0; $i < 1100; $i++) {
    $f = new Fiber(function (): void {
        $fp = fopen('cw://Q', 'r');
        set_error_handler(fn () => true);
        fread($fp, 1);
        restore_error_handler();
    });
    $names[spl_object_id($f)] = 'Q';
    $f->start();
    FiberIo\enable(fn ($s, $e, $t) => Fiber::suspend());
    $f->resume();
    FiberIo\disable();
}
fopen('/nonexistent/after-cycles', 'r');
echo "end\n";
?>
--EXPECT--
enabled while A and B are suspended in fread()
  [A] fopen(): Failed to open stream: No such file or directory
  [B] fopen(): Failed to open stream: No such file or directory
  [main] fopen(): Failed to open stream: No such file or directory
  [C] fopen(): Failed to open stream: No such file or directory
  [main] fopen(): Failed to open stream: No such file or directory
end
