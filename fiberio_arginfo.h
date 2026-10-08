/* This is a generated file, edit the .stub.php file instead.
 * Stub hash: c9f68f5dbb5816a3019ffb942ecfde48c5d75ef1 */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_FiberIo_enable, 0, 1, IS_VOID, 0)
	ZEND_ARG_TYPE_INFO(0, waiter, IS_CALLABLE, 0)
	ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, hooks, IS_LONG, 0, "FiberIo\\HOOK_ALL")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_FiberIo_disable, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_FiberIo_enabled, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_FUNCTION(FiberIo_enable);
ZEND_FUNCTION(FiberIo_disable);
ZEND_FUNCTION(FiberIo_enabled);

static const zend_function_entry ext_functions[] = {
	ZEND_RAW_FENTRY(ZEND_NS_NAME("FiberIo", "enable"), zif_FiberIo_enable, arginfo_FiberIo_enable, 0, NULL, NULL)
	ZEND_RAW_FENTRY(ZEND_NS_NAME("FiberIo", "disable"), zif_FiberIo_disable, arginfo_FiberIo_disable, 0, NULL, NULL)
	ZEND_RAW_FENTRY(ZEND_NS_NAME("FiberIo", "enabled"), zif_FiberIo_enabled, arginfo_FiberIo_enabled, 0, NULL, NULL)
	ZEND_FE_END
};

static void register_fiberio_symbols(int module_number)
{
	REGISTER_LONG_CONSTANT("FiberIo\\READABLE", FIBERIO_READABLE, CONST_PERSISTENT);
	REGISTER_LONG_CONSTANT("FiberIo\\WRITABLE", FIBERIO_WRITABLE, CONST_PERSISTENT);
	REGISTER_LONG_CONSTANT("FiberIo\\HOOK_SLEEP", FIBERIO_HOOK_SLEEP, CONST_PERSISTENT);
	REGISTER_LONG_CONSTANT("FiberIo\\HOOK_DNS", FIBERIO_HOOK_DNS, CONST_PERSISTENT);
	REGISTER_LONG_CONSTANT("FiberIo\\HOOK_SSL", FIBERIO_HOOK_SSL, CONST_PERSISTENT);
	REGISTER_LONG_CONSTANT("FiberIo\\HOOK_ALL", FIBERIO_HOOK_ALL, CONST_PERSISTENT);
}
