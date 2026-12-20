// Each failed compilation must leave the same VM usable by the next one.
foreach (source in [
    "return \"unfinished",
    "return !!(",
    "let [x, y] = (",
    "class C { constructor(x = ) {} }",
    "function f() { function g() { break } }",
    "const t = { values = [1, missing] }",
    "const a = [{ x = 1, x = 2 }]"
]) {
    local failed = false
    try {
        compilestring(source)
    }
    catch (e) {
        failed = true
        println(e)
    }
    assert(failed)
    assert(compilestring("return 42")() == 42)
}
