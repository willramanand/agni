"""LC2. Check sealed declarations and prevent new name-based dispatch."""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'src'
REGISTRY = SOURCE / 'lang_items.hpp'


def registry():
    text = REGISTRY.read_text(encoding='utf-8')
    types = re.findall(r'\{LangItem::(\w+),\s*"(std\.[\w.]+)",\s*LangItemKind::(\w+)', text)
    module = re.search(r'reflect_module = "(std\.[\w.]+)";', text)[1]
    wrappers = re.findall(r'\{"(\w+)",\s*"([\w.]+)",\s*\d+,\s*\d+,\s*ReflectRole::\w+\}', text)
    return types + [(marker, f'{module}.{name}', 'Fn') for marker, name in wrappers]


def sources():
    for path in sorted(SOURCE.rglob('*')):
        if path.suffix in {'.cpp', '.hpp', '.inc'} and path != REGISTRY:
            text = path.read_text(encoding='utf-8')
            yield path.relative_to(SOURCE).as_posix(), re.sub(r'//[^\n]*|/\*.*?\*/', '', text, flags=re.S)


class LangItemInventory(unittest.TestCase):
    def test_formatter_choices_match_registry(self):
        layout = (ROOT / 'tools' / 'fmt-cx' / 'layout.cx').read_text(encoding='utf-8')
        choices = re.search(r'fn lang_item\([^{]*\{\s*let names = "([^"]+)"\.bytes\(\)', layout)
        self.assertIsNotNone(choices)
        self.assertEqual(choices[1].split(), [name for name, _, _ in registry()])

    def test_registry_matches_shipped_sources(self):
        expected = registry()
        self.assertTrue(expected)
        self.assertEqual(len({name for name, _, _ in expected}), len(expected))
        found = []
        for path in (ROOT / 'stdlib' / 'std').rglob('*.cx'):
            text = path.read_text(encoding='utf-8')
            for match in re.finditer(r'^\s*@runtime::lang_item\("(\w+)"\)', text, re.M):
                module = re.search(r'^module ([\w:]+);', text, re.M)
                declaration = re.match(r'\s*pub (ref struct|c struct|struct|enum|interface|fn) ([\w.]+)',
                                       text[match.end():])
                self.assertIsNotNone(module, path)
                self.assertIsNotNone(declaration, path)
                kind = declaration[1].title().replace(' ', '')
                found.append((match[1], module[1].replace('::', '.') + '.' + declaration[2], kind))
        self.assertCountEqual(found, expected)

    def test_no_role_by_spelling(self):
        roles, paths, _ = zip(*registry())
        wrappers = [path.removeprefix('std.reflect.') for _, path, kind in registry() if kind == 'Fn']
        role = r'"(?:' + '|'.join(map(re.escape, [*roles, *wrappers])) + r')"'
        path = r'"(?:' + '|'.join(map(re.escape, paths)) + r')"'
        name = r'\bname(?:\.str\(\))?'
        compare = r'\s*(?:==|!=)\s*'
        owner = r'(?:\w+(?:\.|->))*'
        bare_alias = r'\b(?:string_view|cstr|wstr)_name\b'
        pattern = re.compile('|'.join([name + compare + role, role + compare + owner + name,
                                       path, bare_alias]))
        for source, text in sources():
            # @meta::fields("all") is a separate declaration annotation.
            text = text.replace('a.space == "meta" && a.name == "fields"', '')
            for match in pattern.finditer(text):
                self.fail(f'{source} uses a sealed role by spelling: {match[0]}')

    def test_literal_predicates_require_traits(self):
        header = (SOURCE / 'crux.hpp').read_text(encoding='utf-8')
        for predicate in ('string_view', 'c_string'):
            body = re.search(r'bool ' + predicate + r'\(\) const \{([^{}]*)\}', header)
            self.assertIsNotNone(body)
            self.assertNotRegex(body[1], r'\bname\b|_path\b')
        checker = (SOURCE / 'checker.cpp').read_text(encoding='utf-8')
        resolver = re.search(r'static const Structure\* require_lang_struct\(.*?\n\}'
                             r'\s*static Type lang_item_type\(.*?\n\}', checker, re.S)
        self.assertIsNotNone(resolver)
        self.assertIn('program.lang_struct(id)', resolver[0])
        self.assertNotRegex(resolver[0], r'\bcanonical_type\(|\bType\s*\{')

    def test_no_role_lookup_by_module(self):
        module = re.compile(r'"(std\.(?:iter|task|ops|hash|meta|reflect|flags|test|math\.(?:fast|linalg)))"')
        found = [(source, name) for source, text in sources() for name in module.findall(text)]
        self.assertCountEqual(found, [('builtin_roles.hpp', 'std.meta'),
                                      ('builtin_roles.hpp', 'std.reflect'),
                                      ('builtin_roles.hpp', 'std.math.fast')])

    def test_remaining_module_checks(self):
        # structural-capabilities.md §7. Retire each entry with the owning row.
        contracts = ['std.memory.arena'] * 4 + ['std.dylib'] * 2 + ['std.thread', 'std.jobs']
        lc5 = [('checker.cpp', name) for name in contracts]
        hooks = ['std.env', 'std.io', 'std.io.', 'std.thread', 'std.crash', 'std.os.signal']
        lc7 = [(source, name) for source in ('lowering/abi.cpp', 'build_cache.cpp') for name in hooks]
        lc7 += [('checker.cpp', 'std.fmt'), ('checker.cpp', 'std.sys.vendor.')]
        # Literal imports avoid importing their own unit. Simd is a primitive.
        language = [('parser.cpp', 'std.string.view'), ('parser.cpp', 'std.ffi.cstr'),
                    ('checker.cpp', 'std.simd.Simd')]
        # Catch aliases like selected->first->name as well as unit->module.name.
        pattern = re.compile(r'(?:==|!=|(?:starts_with|ends_with|contains)\()\s*"(std\.[\w.]+)"|'
                             r'"(std\.[\w.]+)"\s*(?:==|!=)')
        found = [(source, lhs or rhs) for source, text in sources() for lhs, rhs in pattern.findall(text)]
        self.assertCountEqual(found, lc5 + lc7 + language)

    def test_fast_math_rows(self):
        registry = (SOURCE / 'builtin_roles.hpp').read_text(encoding='utf-8')
        rows = re.findall(r'\{"(\w+)", (\d+)\}', registry.split('fast_math_roles =')[1])
        unary = 'sin cos sin_cos tan atan exp exp2 ln log2 rsqrt recip'.split()
        self.assertCountEqual(rows, [(name, '1') for name in unary] + [('atan2', '2'), ('pow', '2')])
        source = (ROOT / 'stdlib' / 'std' / 'math' / 'fast.cx').read_text(encoding='utf-8')
        self.assertEqual(re.sub(r'//[^\n]*', '', source).strip(), 'module std::math::fast;')

    def test_builtin_registry_matches_shipped_sources(self):
        text = (SOURCE / 'builtin_roles.hpp').read_text(encoding='utf-8')
        modules = dict(re.findall(r'case BuiltinFamily::(\w+):\s*return "(std\.[\w.]+)";', text))
        rows = re.findall(r'\{BuiltinFamily::(\w+),\s*"([\w.]+)"\}', text)
        expected = [(modules[family], name) for family, name in rows]
        self.assertTrue(expected)
        self.assertEqual(len(set(expected)), len(expected))
        found = []
        for path in (ROOT / 'stdlib' / 'std').rglob('*.cx'):
            text = path.read_text(encoding='utf-8')
            for marker in re.finditer(r'^\s*@runtime::builtin\b', text, re.M):
                module = re.search(r'^module ([\w:]+);', text, re.M)
                declaration = re.match(r'\s*(?:pub(?:\(std\))?\s+)?(?:unsafe\s+)?fn\s+([\w.]+)',
                                       text[marker.end():])
                self.assertIsNotNone(module, path)
                self.assertIsNotNone(declaration, path)
                found.append((module[1].replace('::', '.'), declaration[1]))
        self.assertCountEqual(found, expected)

    def test_no_builtin_dispatch_by_link_name_or_module(self):
        shortcut = re.compile(r'crux_fn_std\.meta\$|(?:==|!=)\s*"std\.(?:atomic|memory(?:\.core)?)"'
                              r'|"std\.(?:atomic|memory(?:\.core)?)"\s*(?:==|!=)')
        for source, text in sources():
            for match in shortcut.finditer(text):
                self.fail(f'{source} dispatches by builtin spelling: {match[0]}')

    def test_generated_intrinsic_modules(self):
        text = (SOURCE / 'arch_intrinsics.hpp').read_text(encoding='utf-8')
        owners = re.findall(r'\{"std\.arch\.(\w+)", "(\w+)"\}', text)
        self.assertCountEqual(owners, [('x86_64', 'x86_64'), ('aarch64', 'aarch64')])
        vectors = re.findall(r'\{"(M\w+)", "(\w+)"\}', text)
        self.assertTrue(vectors)
        for module, arch in owners:
            source = (ROOT / 'stdlib' / 'std' / 'arch' / (module + '.cx')).read_text(encoding='utf-8')
            self.assertIn(f'module std::arch::{module};', source)
            declared = re.findall(r'^pub distinct (\w+): (\w+);', source, re.M)
            self.assertCountEqual(declared, vectors if arch == 'x86_64' else [])
        for source, body in sources():
            if source != 'arch_intrinsics.hpp':
                self.assertNotRegex(body, r'"std\.arch\.(?:x86_64|aarch64)\b', source)

    def test_no_module_name_dispatch(self):
        pattern = re.compile(r'\bmodule_name\s*(?:==|!=)\s*"(std\.[\w.]+)"|'
                             r'"(std\.[\w.]+)"\s*(?:==|!=)\s*(?:\w+(?:\.|->))*module_name\b|'
                             r'\b(is_(?:memory|atomic)_module)\s*\(')
        for source, text in sources():
            self.assertNotRegex(text, pattern, source)


if __name__ == '__main__':
    unittest.main()
