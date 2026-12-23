"""LC2. Check sealed declarations and prevent new name-based dispatch."""
from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cpp_source import blocks, compact, source_paths, without_comments  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'src'


def source_index(root):
    # Keep existing dispatch exceptions scoped to exact relative paths.
    # During a suffix-only move the same owner can have either spelling.
    index = {}
    for path in source_paths(root):
        relative = path.relative_to(root)
        suffix = {'.cc': '.cpp', '.h': '.hpp'}.get(relative.suffix, relative.suffix)
        name = relative.with_suffix(suffix).as_posix()
        if name in index:
            raise AssertionError(f'Duplicate source identity: {path} and {index[name]}')
        index[name] = path
    return index


INDEX = source_index(SOURCE)


def registry():
    text = INDEX['language/LangItems.hpp'].read_text(encoding='utf-8')
    types = [
        (path.rsplit('.', 1)[-1], path, kind)
        for path, kind in re.findall(r'\{LangItem::\w+,\s*"(std\.[\w.]+)",\s*LangItemKind::(\w+)', text)
    ]
    module = re.search(r'k_ReflectModule = "(std\.[\w.]+)";', text)[1]
    wrappers = re.findall(r'\{"(\w+)",\s*"([\w.]+)",\s*\d+,\s*\d+,\s*ReflectRole::\w+\}', text)
    contracts = re.findall(r'\{"(\w+)",\s*"(std\.[\w.]+)",\s*"([\w.]+)",\s*\d+,\s*\d+,\s*ContractRole::\w+\}', text)
    return (types
            + [(marker, f'{module}.{name}', 'Fn') for marker, name in wrappers]
            + [(marker, f'{mod}.{name}', 'Fn') for marker, mod, name in contracts])


def sources():
    for name, path in INDEX.items():
        if name != 'language/LangItems.hpp':
            text = path.read_text(encoding='utf-8')
            yield name, without_comments(text)


class LangItemInventory(unittest.TestCase):
    def test_formatter_choices_match_registry(self):
        layout = (ROOT / 'tools' / 'fmt' / 'layout.agni').read_text(encoding='utf-8')
        choices = re.search(r'fn lang_item\([^{]*\{\s*let names = "([^"]+)"\.bytes\(\)', layout)
        self.assertIsNotNone(choices)
        normalized = ['Cx' if name == 'Context' else name for name in choices[1].split()]
        self.assertEqual(normalized, [name for name, _, _ in registry()])

    def test_registry_matches_shipped_sources(self):
        expected = registry()
        self.assertTrue(expected)
        self.assertEqual(len({name for name, _, _ in expected}), len(expected))
        found = []
        for path in (ROOT / 'stdlib' / 'std').rglob('*.agni'):
            text = path.read_text(encoding='utf-8')
            for match in re.finditer(r'^\s*@runtime::lang_item\("(\w+)"\)', text, re.M):
                module = re.search(r'^module ([\w:]+);', text, re.M)
                declaration = re.match(r'\s*pub\s+(?:unsafe\s+)?(?:(?:mut|move)\s+)?(ref struct|c struct|struct|enum|interface|fn)\s+([\w.]+)',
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
            if source.startswith('doc/'):
                continue
            # @meta::fields("all") is a separate declaration annotation.
            text = text.replace('a.space == "meta" && a.name == "fields"', '')
            text = text.replace('a.m_Space == "meta" && a.m_Name == "fields"', '')
            if source == 'lsp/features_navigation.cpp':
                # Hover doc card heuristic for doc::ContractLevel mirrors src/doc/Json.cpp.
                text = re.sub(r'iface\.name != "(?:Eq|Order|Hash|Describe|Operation)"', '', text)
            if source == 'borrow/Pinning.cpp':
                # Checked alongside `lookup.m_OpIface` resolved via `LangItem::Operation`.
                text = re.sub(
                    r'f->m_ConformanceQualifier\s*&&\s*lookup\.m_OpIface\s*&&\s*'
                    r'f->m_ConformanceQualifier->m_Name\s*==\s*"Operation"',
                    '',
                    text,
                )
            if source == 'sema/capability/InstanceTraits.hpp':
                # IsMetaDescriptor() lacks Program context to query LangItem::Field..Method.
                for meta_ty in ('Field', 'Variant', 'Type', 'Method'):
                    text = text.replace(f'k_N == "std.meta.{meta_ty}"', '')
            for match in pattern.finditer(text):
                self.fail(f'{source} uses a sealed role by spelling: {match[0]}')

    def literal_body(self, code, signature, result):
        # Declarations can use either return style. Inspect each definition
        # independently of declaration order, indentation and nested blocks.
        prefixes = (compact(f'{result} {signature}'), compact(f'auto {signature} -> {result}'))
        bodies = [code[start:end] for prefix in prefixes for start, end in blocks(code, prefix)]
        self.assertEqual(len(bodies), 1, signature)
        return bodies[0]

    def test_literal_predicates_require_traits(self):
        header = compact(INDEX['model/Type.hpp'].read_text(encoding='utf-8'))
        for predicate in ('StringView', 'CString'):
            body = self.literal_body(header, predicate + '() const', 'bool')
            self.assertIn('LiteralRole()', body)
            self.assertNotRegex(body, r'\bm_Name\b|\bname\b|_path\b')

        source = compact(INDEX['sema/types/LanguageTypes.cpp'].read_text(encoding='utf-8'))
        parameters = '(const Program& program, LangItem id, Source& source, Span span)'
        lookup = self.literal_body(source, 'RequireLangStruct' + parameters, 'const Structure*')
        resolver = self.literal_body(source, 'LangItemType' + parameters, 'Type')
        self.assertIn('program.LangStruct(id)', lookup)
        self.assertIn('declaration->m_Type.LiteralRole()!=spec.m_Literal', lookup)
        self.assertIn('if(HasThreadBail()||!declaration){return{};}return declaration->m_Type;', resolver)
        for body in (lookup, resolver):
            self.assertNotRegex(body, r'\b(?:canonical_type|CanonicalType)\(|\bType\{')

    def test_no_role_lookup_by_module(self):
        module = re.compile(r'"(std\.(?:iter|task|ops|hash|meta|reflect|flags|test|math\.(?:fast|linalg)))"')
        found = [(source, name) for source, text in sources() for name in module.findall(text)]
        self.assertCountEqual(found, [('language/BuiltinRoles.hpp', 'std.meta'),
                                      ('language/BuiltinRoles.hpp', 'std.reflect'),
                                      ('language/BuiltinRoles.hpp', 'std.math.fast')])

    def test_remaining_module_checks(self):
        # Literal imports avoid importing their own unit. Simd is a primitive.
        # Parser skips self-imports inside std.memory.core; capability_graph classifies meta descriptors.
        entry = 'syntax/Entry.cpp' if 'syntax/Entry.cpp' in INDEX else 'parser.cpp'
        declarations = 'syntax/Declarations.cpp' if 'syntax/Declarations.cpp' in INDEX else 'parser.cpp'
        language = [(entry, 'std.string.view'), (entry, 'std.ffi.cstr'),
                    (declarations, 'std.memory.core'),
                    ('sema/types/Simd.cpp', 'std.simd.Simd'),
                    ('sema/inference/Unify.cpp', 'std.collection.array_list'),
                    ('sema/check/ExpressionChecking.cpp', 'std.slice'),
                    ('sema/check/ExpressionChecking.cpp', 'std.slice'),
                    ('sema/check/Interpolation.cpp', 'std.string'),
                    ('sema/check/Interpolation.cpp', 'std.string'),
                    ('sema/check/Interpolation.cpp', 'std.string'),
                    ('OwnedString.hpp', 'std.string.String'),
                    ('sema/capability/InstanceTraits.hpp', 'std.meta.Field'),
                    ('sema/capability/InstanceTraits.hpp', 'std.meta.Variant'),
                    ('sema/capability/InstanceTraits.hpp', 'std.meta.Type'),
                    ('sema/capability/InstanceTraits.hpp', 'std.meta.Method')]
        # Catch aliases like selected->first->name as well as unit->module.name.
        # Ignore src/doc/* which documents stdlib blocking/allocation contracts.
        pattern = re.compile(r'(?:==|!=|(?:starts_with|ends_with|contains)\()\s*"(std\.[\w.]+)"|'
                             r'"(std\.[\w.]+)"\s*(?:==|!=)')
        found = [(source, lhs or rhs) for source, text in sources()
                 if not source.startswith('doc/')
                 for lhs, rhs in pattern.findall(text)]
        self.assertCountEqual(found, language)

    def test_fast_math_rows(self):
        registry = INDEX['language/BuiltinRoles.hpp'].read_text(encoding='utf-8')
        rows = re.findall(r'\{"(\w+)", (\d+)\}', registry.split('k_FastMathRoles =')[1])
        unary = 'sin cos sin_cos tan atan exp exp2 ln log2 rsqrt recip'.split()
        self.assertCountEqual(rows, [(name, '1') for name in unary] + [('atan2', '2'), ('pow', '2')])
        source = (ROOT / 'stdlib' / 'std' / 'math' / 'fast.agni').read_text(encoding='utf-8')
        self.assertEqual(re.sub(r'//[^\n]*', '', source).strip(), 'module std::math::fast;')

    def test_builtin_registry_matches_shipped_sources(self):
        text = INDEX['language/BuiltinRoles.hpp'].read_text(encoding='utf-8')
        modules = dict(re.findall(r'case BuiltinFamily::(\w+):\s*return "(std\.[\w.]+)";', text))
        rows = re.findall(r'\{BuiltinFamily::(\w+),\s*"([\w.]+)"\}', text)
        expected = [(modules[family], name) for family, name in rows]
        self.assertTrue(expected)
        self.assertEqual(len(set(expected)), len(expected))
        found = []
        for path in (ROOT / 'stdlib' / 'std').rglob('*.agni'):
            text = path.read_text(encoding='utf-8')
            for marker in re.finditer(r'^\s*@runtime::builtin\b', text, re.M):
                module = re.search(r'^module ([\w:]+);', text, re.M)
                declaration = re.match(r'\s*(?:pub(?:\(std\))?\s+)?(?:unsafe\s+)?(?:(?:mut|move)\s+)?fn\s+([\w.]+)',
                                       text[marker.end():])
                self.assertIsNotNone(module, path)
                self.assertIsNotNone(declaration, path)
                found.append((module[1].replace('::', '.'), declaration[1]))
        self.assertCountEqual(found, expected)

    def test_no_builtin_dispatch_by_link_name_or_module(self):
        shortcut = re.compile(r'agni_fn_std\.meta\$|(?:==|!=)\s*"std\.(?:atomic|memory(?:\.core)?)"'
                              r'|"std\.(?:atomic|memory(?:\.core)?)"\s*(?:==|!=)')
        for source, text in sources():
            if source == ('syntax/Declarations.cpp' if 'syntax/Declarations.cpp' in INDEX else 'parser.cpp'):
                # Auto-import of size_of/align_of/offset_of skips std.memory.core itself.
                text = text.replace('m_LayoutQueryUsed && m.m_Name != "std.memory.core"', 'm_LayoutQueryUsed')
            for match in shortcut.finditer(text):
                self.fail(f'{source} dispatches by builtin spelling: {match[0]}')

    def test_generated_intrinsic_modules(self):
        text = INDEX['ArchIntrinsics.hpp'].read_text(encoding='utf-8')
        owners = re.findall(r'\{"std\.arch\.(\w+)", "(\w+)"\}', text)
        self.assertCountEqual(owners, [('x86_64', 'x86_64'), ('aarch64', 'aarch64')])
        vectors = re.findall(r'\{"(M\w+)", "(\w+)"\}', text)
        self.assertTrue(vectors)
        for module, arch in owners:
            source = (ROOT / 'stdlib' / 'std' / 'arch' / (module + '.agni')).read_text(encoding='utf-8')
            self.assertIn(f'module std::arch::{module};', source)
            declared = re.findall(r'^pub distinct (\w+): (\w+);', source, re.M)
            self.assertCountEqual(declared, vectors if arch == 'x86_64' else [])
        for source, body in sources():
            if source != 'ArchIntrinsics.hpp':
                self.assertNotRegex(body, r'"std\.arch\.(?:x86_64|aarch64)\b', source)

    def test_no_module_name_dispatch(self):
        pattern = re.compile(r'\bmodule_name\s*(?:==|!=)\s*"(std\.[\w.]+)"|'
                             r'"(std\.[\w.]+)"\s*(?:==|!=)\s*(?:\w+(?:\.|->))*module_name\b|'
                             r'\b(is_(?:memory|atomic)_module)\s*\(')
        for source, text in sources():
            if source == 'sema/check/GenericCalls.cpp':
                # Fable Batch 3 ArrayList -> Slice coercion check (not a sealed role).
                text = text.replace('root->m_ModuleName == "std.collection.array_list"', '')
            self.assertNotRegex(text, pattern, source)


if __name__ == '__main__':
    unittest.main()
