"""Validate the migrated Agni host subtree against its own target commands."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "tests"))
import check_cpp
import cpp_source

STANDARD = ROOT
HOST_TESTS = ROOT / "tests/host"
VERSIONS = set(json.loads((ROOT / "cmake/HostToolchains.json").read_text(encoding="utf-8"))["versions"])


def run(command, *, cwd=ROOT, data=None):
    result = subprocess.run(command, cwd=cwd, input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode:
        output = (result.stdout + result.stderr).decode("utf-8", errors="replace")
        raise RuntimeError(f"{command[0]} exited {result.returncode}\n{output}")
    return result.stdout


def require_version(text, expected):
    if expected not in VERSIONS or not re.search(rf"\bversion {re.escape(expected)}(?:\s|$)", text):
        raise RuntimeError(f"expected a pinned LLVM release ({expected}), got {text.strip()}")


def arguments(row):
    if "arguments" in row:
        return row["arguments"]
    if os.name != "nt":
        return shlex.split(row["command"])
    import ctypes
    split = ctypes.windll.shell32.CommandLineToArgvW
    split.restype = ctypes.POINTER(ctypes.c_wchar_p)
    count = ctypes.c_int()
    argv = split(row["command"], ctypes.byref(count))
    if not argv:
        raise ctypes.WinError()
    try:
        return argv[:count.value]
    finally:
        ctypes.windll.kernel32.LocalFree(argv)


def header_flags(header, row):
    args = iter(arguments(row)[1:])
    flags = []
    for arg in args:
        if arg == "-o":
            next(args, None)
        elif arg.startswith(("-include", "/FI", "-FI")):
            raise RuntimeError(f"{header}: forced includes can hide missing prerequisites")
        elif arg != "-c" and Path(arg) != Path(row["file"]):
            flags.append(arg)
    return flags


def check_no_nested_configs(root=ROOT):
    nested = sorted(
        p.relative_to(root).as_posix()
        for base in (root / "src", root / "tests")
        if base.is_dir()
        for p in base.rglob("*")
        if p.is_file() and p.name in {".clang-format", ".clang-tidy"}
    )
    if nested:
        raise RuntimeError(f"unexpected nested formatter/tidy config(s): {nested}")
FILES = {"HostProfileTests.cpp": "cpp_test", "CallingConventionTests.cpp": "cpp_test",
         "ParseCountTests.cpp": "cpp_test", "JsonEscapeTests.cpp": "cpp_test",
         "BorrowOptionsTests.cpp": "cpp_test", "MarkdownRecoveryTests.cpp": "cpp_test",
         "JsonProtocolTests.cpp": "cpp_test"}
MODULES = {
    'src': {
        'AnalysisSession.cpp': 'cpp_source',
        'AnalysisSession.hpp': 'cpp_header',
        'ArchIntrinsics.cpp': 'cpp_source',
        'ArchIntrinsics.hpp': 'cpp_header',
        'AssociatedProjection.hpp': 'cpp_header',
        'AsyncChecks.hpp': 'cpp_header',
        'AsyncTransform.cpp': 'cpp_source',
        'CSource.cpp': 'cpp_source',
        'CSource.hpp': 'cpp_header',
        'CapabilityGraph.cpp': 'cpp_source',
        'CapabilityGraph.hpp': 'cpp_header',
        'Checker.cpp': 'cpp_source',
        'CompilerIdentity.cpp': 'cpp_source',
        'CompilerIdentity.hpp': 'cpp_header',
        'ConstEval.cpp': 'cpp_source',
        'ConstEval.hpp': 'cpp_header',
        'Daemon.cpp': 'cpp_source',
        'Daemon.hpp': 'cpp_header',
        'DiagnosticIndex.cpp': 'cpp_source',
        'DiagnosticIndex.hpp': 'cpp_header',
        'DiagnosticRelated.hpp': 'cpp_header',
        'DiagnosticRender.cpp': 'cpp_source',
        'DiagnosticRender.hpp': 'cpp_header',
        'DiagnosticRules.hpp': 'cpp_header',
        'GitSource.cpp': 'cpp_source',
        'GitSource.hpp': 'cpp_header',
        'ImportInsertion.hpp': 'cpp_header',
        'IrFailure.cpp': 'cpp_source',
        'Lint.cpp': 'cpp_source',
        'LintPolicy.cpp': 'cpp_source',
        'LintPolicy.hpp': 'cpp_header',
        'MemoryOps.hpp': 'cpp_header',
        'NativeTools.hpp': 'cpp_header',
        'Natvis.cpp': 'cpp_source',
        'Natvis.hpp': 'cpp_header',
        'Noop.cpp': 'cpp_source',
        'Noop.hpp': 'cpp_header',
        'OwnedString.hpp': 'cpp_header',
        'Progress.cpp': 'cpp_source',
        'Progress.hpp': 'cpp_header',
        'RegistrySource.cpp': 'cpp_source',
        'RegistrySource.hpp': 'cpp_header',
        'Resolution.cpp': 'cpp_source',
        'RuntimeEmbed.cpp': 'cpp_source',
        'RuntimeEmbed.hpp': 'cpp_header',
        'Stack.cpp': 'cpp_source',
        'Stack.hpp': 'cpp_header',
        'StageTimer.hpp': 'cpp_header',
        'Target.cpp': 'cpp_source',
        'Target.hpp': 'cpp_header',
        'TomlInclude.hpp': 'cpp_header',
        'TypedWalk.hpp': 'cpp_header',
        'Upgrade.cpp': 'cpp_source',
        'Upgrade.hpp': 'cpp_header',
        'Utf8.h': 'c_header',
        'ValueRequirements.hpp': 'cpp_header',
        'VerifyIncremental.cpp': 'cpp_source',
        'VerifyIncremental.hpp': 'cpp_header',
        'WindowsSdk.cpp': 'cpp_source',
        'WorkCounts.hpp': 'cpp_header',
        'diagnostic_chapters.inc': 'inc_fragment',
        'diagnostic_index.inc': 'inc_fragment',
        'lint_idioms.def': 'def_fragment',
        'lint_idioms.inc': 'inc_fragment',
        'lint_quality.def': 'def_fragment',
        'lint_quality.inc': 'inc_fragment',
    },
    'src/abi': {
        'CallingConvention.cpp': 'cpp_source',
        'CallingConvention.hpp': 'cpp_header',
    },
    'src/analysis': {
        'BodyRecheck.cpp': 'cpp_source',
        'BorrowPass.cpp': 'cpp_source',
        'BorrowPolicy.cpp': 'cpp_source',
        'BorrowPolicy.hpp': 'cpp_header',
        'ModuleAdmission.cpp': 'cpp_source',
        'ModuleAdmission.hpp': 'cpp_header',
        'PassReport.hpp': 'cpp_header',
        'Recheck.hpp': 'cpp_header',
        'Resolution.hpp': 'cpp_header',
        'ResolutionIndex.hpp': 'cpp_header',
    },
    'src/backend': {
        'IrFailure.hpp': 'cpp_header',
        'llvm/Emit.cpp': 'cpp_source',
        'llvm/Emit.hpp': 'cpp_header',
        'llvm/LlvmApi.cpp': 'cpp_source',
        'llvm/LlvmApi.hpp': 'cpp_header',
        'llvm/LlvmSink.cpp': 'cpp_source',
        'llvm/LlvmSink.hpp': 'cpp_header',
        'llvm/Lower.cpp': 'cpp_source',
        'llvm/Lower.hpp': 'cpp_header',
        'llvm/ModuleSections.cpp': 'cpp_source',
        'llvm/ModuleSections.hpp': 'cpp_header',
        'llvm/OptReport.cpp': 'cpp_source',
        'llvm/OptReport.hpp': 'cpp_header',
        'llvm/Optimization.cpp': 'cpp_source',
        'llvm/Optimization.hpp': 'cpp_header',
        'llvm/Ownership.hpp': 'cpp_header',
        'llvm/SinkAttributes.cpp': 'cpp_source',
        'llvm/SinkCalls.cpp': 'cpp_source',
        'llvm/SinkCheck.cpp': 'cpp_source',
        'llvm/SinkCheck.hpp': 'cpp_header',
        'llvm/SinkCoverage.cpp': 'cpp_source',
        'llvm/SinkCoverage.hpp': 'cpp_header',
        'llvm/SinkDebug.cpp': 'cpp_source',
        'llvm/SinkDiff.cpp': 'cpp_source',
        'llvm/SinkDiff.hpp': 'cpp_header',
        'llvm/SinkEntry.cpp': 'cpp_source',
        'llvm/SinkFunction.cpp': 'cpp_source',
        'llvm/SinkMemory.cpp': 'cpp_source',
        'llvm/SinkResources.cpp': 'cpp_source',
        'llvm/SinkResources.hpp': 'cpp_header',
        'llvm/SinkSupport.cpp': 'cpp_source',
        'llvm/SinkSupport.hpp': 'cpp_header',
        'llvm/SinkTypes.cpp': 'cpp_source',
        'llvm/SinkValues.cpp': 'cpp_source',
        'llvm/TargetPool.cpp': 'cpp_source',
        'llvm/TargetPool.hpp': 'cpp_header',
        'llvm/Targets.cpp': 'cpp_source',
        'llvm/Targets.hpp': 'cpp_header',
        'llvm/Warmup.cpp': 'cpp_source',
        'llvm/llvm_api.inc': 'inc_fragment',
        'x64/Abi.cpp': 'cpp_source',
        'x64/Abi.hpp': 'cpp_header',
        'x64/Arithmetic.cpp': 'cpp_source',
        'x64/Assembler.hpp': 'cpp_header',
        'x64/Bytes.hpp': 'cpp_header',
        'x64/Calls.cpp': 'cpp_source',
        'x64/Casts.cpp': 'cpp_source',
        'x64/Codeview.cpp': 'cpp_source',
        'x64/Coff.cpp': 'cpp_source',
        'x64/Comparisons.cpp': 'cpp_source',
        'x64/ControlFlow.cpp': 'cpp_source',
        'x64/Dwarf.cpp': 'cpp_source',
        'x64/Elf.cpp': 'cpp_source',
        'x64/EmitX64.cpp': 'cpp_source',
        'x64/EmitX64.hpp': 'cpp_header',
        'x64/Frame.cpp': 'cpp_source',
        'x64/Function.cpp': 'cpp_source',
        'x64/Function.hpp': 'cpp_header',
        'x64/FunctionEncoder.hpp': 'cpp_header',
        'x64/FunctionIr.hpp': 'cpp_header',
        'x64/Globals.cpp': 'cpp_source',
        'x64/Instructions.cpp': 'cpp_source',
        'x64/Intrinsics.cpp': 'cpp_source',
        'x64/Intrinsics.hpp': 'cpp_header',
        'x64/Memory.cpp': 'cpp_source',
        'x64/Object.hpp': 'cpp_header',
        'x64/Registers.hpp': 'cpp_header',
        'x64/Sink.cpp': 'cpp_source',
        'x64/Sink.hpp': 'cpp_header',
        'x64/ValueTypes.cpp': 'cpp_source',
        'x64/ValueTypes.hpp': 'cpp_header',
        'x64/Values.cpp': 'cpp_source',
    },
    'src/base': {
        'Cancellation.cpp': 'cpp_source',
        'Cancellation.hpp': 'cpp_header',
        'DepthLimits.hpp': 'cpp_header',
        'Digest.cpp': 'cpp_source',
        'Digest.hpp': 'cpp_header',
        'FileMetadata.hpp': 'cpp_header',
        'Hash.cpp': 'cpp_source',
        'Hash.hpp': 'cpp_header',
        'Interner.cpp': 'cpp_source',
        'Interner.hpp': 'cpp_header',
        'LengthPrefix.hpp': 'cpp_header',
        'OriginWork.hpp': 'cpp_header',
        'StringHash.hpp': 'cpp_header',
        'concurrency/AdmissionBudget.cpp': 'cpp_source',
        'concurrency/AdmissionBudget.hpp': 'cpp_header',
        'concurrency/Jobserver.cpp': 'cpp_source',
        'concurrency/Jobserver.hpp': 'cpp_header',
        'concurrency/SchedulerTrace.cpp': 'cpp_source',
        'concurrency/SchedulerTrace.hpp': 'cpp_header',
        'concurrency/WorkerLimits.cpp': 'cpp_source',
        'concurrency/WorkerLimits.hpp': 'cpp_header',
        'concurrency/WorkerPool.cpp': 'cpp_source',
        'concurrency/WorkerPool.hpp': 'cpp_header',
    },
    'src/borrow': {
        'Access.cpp': 'cpp_source',
        'BranchJoin.cpp': 'cpp_source',
        'Cfg.cpp': 'cpp_source',
        'Cfg.hpp': 'cpp_header',
        'CfgBackward.cpp': 'cpp_source',
        'CfgForward.cpp': 'cpp_source',
        'CfgInternal.hpp': 'cpp_header',
        'Check.hpp': 'cpp_header',
        'Engine.hpp': 'cpp_header',
        'Evaluate.cpp': 'cpp_source',
        'EvaluateCalls.cpp': 'cpp_source',
        'EvaluateIntrinsics.cpp': 'cpp_source',
        'EvaluatePlaces.cpp': 'cpp_source',
        'Facts.hpp': 'cpp_header',
        'FlowState.cpp': 'cpp_source',
        'FlowState.hpp': 'cpp_header',
        'LoanRegions.cpp': 'cpp_source',
        'LoanSet.cpp': 'cpp_source',
        'LoanSet.hpp': 'cpp_header',
        'LocalState.cpp': 'cpp_source',
        'Moves.cpp': 'cpp_source',
        'Pinning.cpp': 'cpp_source',
        'Pinning.hpp': 'cpp_header',
        'PinningContracts.cpp': 'cpp_source',
        'PinningFlow.cpp': 'cpp_source',
        'PinningInternal.hpp': 'cpp_header',
        'PlaceIndex.cpp': 'cpp_source',
        'PlaceIndex.hpp': 'cpp_header',
        'Places.cpp': 'cpp_source',
        'Places.hpp': 'cpp_header',
        'ReceiverViews.cpp': 'cpp_source',
        'ReceiverViews.hpp': 'cpp_header',
        'Replay.cpp': 'cpp_source',
        'Replay.hpp': 'cpp_header',
        'ResultPaths.cpp': 'cpp_source',
        'Results.hpp': 'cpp_header',
        'ReturnLoans.cpp': 'cpp_source',
        'Run.cpp': 'cpp_source',
        'ScopeExit.cpp': 'cpp_source',
        'Sparse.hpp': 'cpp_header',
        'Ssa.cpp': 'cpp_source',
        'Ssa.hpp': 'cpp_header',
        'StaticDefs.cpp': 'cpp_source',
        'StaticDefs.hpp': 'cpp_header',
        'StoreLoans.cpp': 'cpp_source',
        'StoreValues.cpp': 'cpp_source',
        'Tables.hpp': 'cpp_header',
        'Transfer.cpp': 'cpp_source',
        'Undo.hpp': 'cpp_header',
        'View.hpp': 'cpp_header',
        'Work.hpp': 'cpp_header',
    },
    'src/borrow/options': {
        'BorrowOptions.cpp': 'cpp_source',
        'BorrowOptions.hpp': 'cpp_header',
    },
    'src/cache': {
        'BuildDemand.cpp': 'cpp_source',
        'BuildDemand.hpp': 'cpp_header',
        'CguKeyDelta.cpp': 'cpp_source',
        'CguKeyDelta.hpp': 'cpp_header',
        'CguKeys.cpp': 'cpp_source',
        'CguKeys.hpp': 'cpp_header',
        'CguKeysContext.cpp': 'cpp_source',
        'CguKeysInternal.hpp': 'cpp_header',
        'CheckManifest.cpp': 'cpp_source',
        'CheckManifest.hpp': 'cpp_header',
        'DigestBytes.hpp': 'cpp_header',
        'Files.cpp': 'cpp_source',
        'Files.hpp': 'cpp_header',
        'FnReusePlan.cpp': 'cpp_source',
        'FnReusePlan.hpp': 'cpp_header',
        'FnSummary.cpp': 'cpp_source',
        'FnSummary.hpp': 'cpp_header',
        'InputManifest.cpp': 'cpp_source',
        'InputManifest.hpp': 'cpp_header',
        'InstanceVerdict.cpp': 'cpp_source',
        'InstanceVerdict.hpp': 'cpp_header',
        'KeyFile.cpp': 'cpp_source',
        'KeyFile.hpp': 'cpp_header',
        'Manifest.cpp': 'cpp_source',
        'Manifest.hpp': 'cpp_header',
        'ObjectStore.cpp': 'cpp_source',
        'ObjectStore.hpp': 'cpp_header',
        'PartitionEffects.cpp': 'cpp_source',
        'PartitionEffects.hpp': 'cpp_header',
        'PartitionMemo.cpp': 'cpp_source',
        'PartitionMemo.hpp': 'cpp_header',
        'ProductStream.hpp': 'cpp_header',
        'Products.cpp': 'cpp_source',
        'Products.hpp': 'cpp_header',
        'RecordFields.hpp': 'cpp_header',
        'StatIndex.cpp': 'cpp_source',
        'StatIndex.hpp': 'cpp_header',
        'StdlibCache.cpp': 'cpp_source',
        'StdlibCache.hpp': 'cpp_header',
        'StdlibCount.hpp': 'cpp_header',
        'StdlibEligibility.cpp': 'cpp_source',
        'StdlibEligibility.hpp': 'cpp_header',
        'StdlibFiles.cpp': 'cpp_source',
        'StdlibFiles.hpp': 'cpp_header',
        'StdlibFormat.cpp': 'cpp_source',
        'StdlibFormat.hpp': 'cpp_header',
        'StdlibObjects.cpp': 'cpp_source',
        'StdlibSummaries.cpp': 'cpp_source',
        'StdlibSummaries.hpp': 'cpp_header',
        'Summary.cpp': 'cpp_source',
        'Summary.hpp': 'cpp_header',
        'SummaryFiles.cpp': 'cpp_source',
        'SummaryFiles.hpp': 'cpp_header',
        'SummaryFormat.cpp': 'cpp_source',
        'SummaryFormat.hpp': 'cpp_header',
        'SummaryLimits.hpp': 'cpp_header',
        'SummaryReach.cpp': 'cpp_source',
        'SummaryReach.hpp': 'cpp_header',
        'SummaryReport.cpp': 'cpp_source',
        'SurfaceDependencies.cpp': 'cpp_source',
        'SurfaceDependencies.hpp': 'cpp_header',
        'snapshot/Binary.hpp': 'cpp_header',
        'snapshot/Format.hpp': 'cpp_header',
        'snapshot/Hydrate.cpp': 'cpp_source',
        'snapshot/HydrateFixups.cpp': 'cpp_source',
        'snapshot/HydrateInternal.hpp': 'cpp_header',
        'snapshot/HydrateTables.cpp': 'cpp_source',
        'snapshot/Manifest.cpp': 'cpp_source',
        'snapshot/Manifest.hpp': 'cpp_header',
        'snapshot/ModelReader.cpp': 'cpp_source',
        'snapshot/ModelReader.hpp': 'cpp_header',
        'snapshot/ModelReaderDecls.cpp': 'cpp_source',
        'snapshot/ModelReaderExprs.cpp': 'cpp_source',
        'snapshot/ModelReaderFunctions.cpp': 'cpp_source',
        'snapshot/ModelReaderInternal.hpp': 'cpp_header',
        'snapshot/ModelReaderTypes.cpp': 'cpp_source',
        'snapshot/ModelWriter.cpp': 'cpp_source',
        'snapshot/ModelWriter.hpp': 'cpp_header',
        'snapshot/ModelWriterDecls.cpp': 'cpp_source',
        'snapshot/ModelWriterExprs.cpp': 'cpp_source',
        'snapshot/ModelWriterFunctions.cpp': 'cpp_source',
        'snapshot/ModelWriterTypes.cpp': 'cpp_source',
        'snapshot/PackageDag.cpp': 'cpp_source',
        'snapshot/PackageDag.hpp': 'cpp_header',
        'snapshot/PackageStore.cpp': 'cpp_source',
        'snapshot/PackageStore.hpp': 'cpp_header',
        'snapshot/PackageSurface.cpp': 'cpp_source',
        'snapshot/PackageSurface.hpp': 'cpp_header',
        'snapshot/PackageSurfaceDeps.cpp': 'cpp_source',
        'snapshot/PackageSurfaceInternal.hpp': 'cpp_header',
        'snapshot/PackageSurfaceWrite.cpp': 'cpp_source',
        'snapshot/PointerLookup.cpp': 'cpp_source',
        'snapshot/PointerLookup.hpp': 'cpp_header',
        'snapshot/ProgramTables.cpp': 'cpp_source',
        'snapshot/ProgramTables.hpp': 'cpp_header',
        'snapshot/References.hpp': 'cpp_header',
        'snapshot/SnapshotStore.cpp': 'cpp_source',
        'snapshot/SnapshotStore.hpp': 'cpp_header',
        'snapshot/SnapshotTelemetry.hpp': 'cpp_header',
        'snapshot/SnapshotWriter.cpp': 'cpp_source',
        'snapshot/SnapshotWriter.hpp': 'cpp_header',
        'snapshot/SnapshotWriterDeps.cpp': 'cpp_source',
        'snapshot/SnapshotWriterInternal.hpp': 'cpp_header',
        'snapshot/SnapshotWriterMerge.cpp': 'cpp_source',
        'snapshot/SnapshotWriterTables.cpp': 'cpp_source',
        'snapshot/SourceStamp.hpp': 'cpp_header',
        'snapshot/SyntaxCodec.cpp': 'cpp_source',
        'snapshot/SyntaxCodec.hpp': 'cpp_header',
        'snapshot/SyntaxReader.cpp': 'cpp_source',
        'snapshot/SyntaxReaderDecls.cpp': 'cpp_source',
        'snapshot/SyntaxReaderExprs.cpp': 'cpp_source',
        'snapshot/SyntaxReaderFunctions.cpp': 'cpp_source',
        'snapshot/SyntaxReaderInternal.hpp': 'cpp_header',
        'snapshot/SyntaxReaderTypes.cpp': 'cpp_source',
        'snapshot/SyntaxTraits.hpp': 'cpp_header',
        'snapshot/SyntaxWriter.cpp': 'cpp_source',
        'snapshot/SyntaxWriterDecls.cpp': 'cpp_source',
        'snapshot/SyntaxWriterExprs.cpp': 'cpp_source',
        'snapshot/SyntaxWriterFunctions.cpp': 'cpp_source',
        'snapshot/SyntaxWriterInternal.hpp': 'cpp_header',
        'snapshot/SyntaxWriterTypes.cpp': 'cpp_source',
    },
    'src/cli': {
        'BenchRunner.cpp': 'cpp_source',
        'BenchRunner.hpp': 'cpp_header',
        'BootstrapMain.cpp': 'cpp_source',
        'CInterop.cpp': 'cpp_source',
        'CInterop.hpp': 'cpp_header',
        'CleanCommand.cpp': 'cpp_source',
        'CleanCommand.hpp': 'cpp_header',
        'CliHelp.cpp': 'cpp_source',
        'CliHelp.hpp': 'cpp_header',
        'CommandRoute.cpp': 'cpp_source',
        'CommandRoute.hpp': 'cpp_header',
        'CompilerInputs.cpp': 'cpp_source',
        'CompilerInputs.hpp': 'cpp_header',
        'CompilerTransport.cpp': 'cpp_source',
        'CompilerTransport.hpp': 'cpp_header',
        'AuditCommand.cpp': 'cpp_source',
        'AuditCommand.hpp': 'cpp_header',
        'CoverageReport.cpp': 'cpp_source',
        'CoverageReport.hpp': 'cpp_header',
        'DaemonCommand.cpp': 'cpp_source',
        'DaemonCommand.hpp': 'cpp_header',
        'DebugProbeCommand.cpp': 'cpp_source',
        'DebugProbeCommand.hpp': 'cpp_header',
        'DocCommand.cpp': 'cpp_source',
        'InspectCommand.cpp': 'cpp_source',
        'InspectCommand.hpp': 'cpp_header',
        'DocCommand.hpp': 'cpp_header',
        'FixCommand.cpp': 'cpp_source',
        'FixCommand.hpp': 'cpp_header',
        'Main.cpp': 'cpp_source',
        'ManifestBindings.cpp': 'cpp_source',
        'ManifestBindings.hpp': 'cpp_header',
        'PackageCommand.cpp': 'cpp_source',
        'PackageCommand.hpp': 'cpp_header',
        'ProductPublication.cpp': 'cpp_source',
        'ProductPublication.hpp': 'cpp_header',
        'ProgramRun.cpp': 'cpp_source',
        'ProgramRun.hpp': 'cpp_header',
        'ProjectBuild.cpp': 'cpp_source',
        'ProjectBuild.hpp': 'cpp_header',
        'TestImpact.cpp': 'cpp_source',
        'TestImpact.hpp': 'cpp_header',
        'ProjectCommand.cpp': 'cpp_source',
        'ProjectOptions.cpp': 'cpp_source',
        'ProjectOptions.hpp': 'cpp_header',
        'ProjectPlan.cpp': 'cpp_source',
        'ProjectPlan.hpp': 'cpp_header',
        'ProjectReport.cpp': 'cpp_source',
        'ProjectReport.hpp': 'cpp_header',
        'ProjectRequest.cpp': 'cpp_source',
        'ProjectRequest.hpp': 'cpp_header',
        'Relay.cpp': 'cpp_source',
        'Relay.hpp': 'cpp_header',
        'Runner.cpp': 'cpp_source',
        'Runner.hpp': 'cpp_header',
        'SymbolizeCommand.cpp': 'cpp_source',
        'SymbolizeCommand.hpp': 'cpp_header',
        'SymbolizeSupport.cpp': 'cpp_source',
        'SymbolizeSupport.hpp': 'cpp_header',
        'TargetDoctor.cpp': 'cpp_source',
        'TargetDoctor.hpp': 'cpp_header',
        'TargetStore.cpp': 'cpp_source',
        'TargetStore.hpp': 'cpp_header',
        'TerminalMenu.cpp': 'cpp_source',
        'TerminalMenu.hpp': 'cpp_header',
        'TestBundle.cpp': 'cpp_source',
        'TestBundle.hpp': 'cpp_header',
        'TestCommand.cpp': 'cpp_source',
        'TestCommand.hpp': 'cpp_header',
        'TestInputs.cpp': 'cpp_source',
        'TestInputs.hpp': 'cpp_header',
        'UnitTestRunner.cpp': 'cpp_source',
        'UnitTestRunner.hpp': 'cpp_header',
    },
    'src/daemon': {
        'ClientSession.cpp': 'cpp_source',
        'CompileWorker.cpp': 'cpp_source',
        'CompileWorker.hpp': 'cpp_header',
        'DaemonBudget.cpp': 'cpp_source',
        'DaemonBudget.hpp': 'cpp_header',
        'DaemonCache.cpp': 'cpp_source',
        'DaemonCache.hpp': 'cpp_header',
        'FileClock.hpp': 'cpp_header',
        'Lru.hpp': 'cpp_header',
        'MetadataCache.hpp': 'cpp_header',
        'ModuleCache.hpp': 'cpp_header',
        'ServerLoop.cpp': 'cpp_source',
        'ServerSpawn.cpp': 'cpp_source',
        'ServerSpawn.hpp': 'cpp_header',
        'SnapshotCache.hpp': 'cpp_header',
        'Transport.cpp': 'cpp_source',
        'Transport.hpp': 'cpp_header',
        'WarmProgram.cpp': 'cpp_source',
        'WarmProgram.hpp': 'cpp_header',
        'WireProtocol.cpp': 'cpp_source',
        'WireProtocol.hpp': 'cpp_header',
    },
    'src/diagnostics': {
        'Diagnostic.hpp': 'cpp_header',
        'ItemPaths.cpp': 'cpp_source',
        'ItemPaths.hpp': 'cpp_header',
        'Recovery.cpp': 'cpp_source',
        'Recovery.hpp': 'cpp_header',
        'Report.cpp': 'cpp_source',
        'ScanReport.cpp': 'cpp_source',
        'ScanReport.hpp': 'cpp_header',
        'SemanticOptions.cpp': 'cpp_source',
        'SemanticOptions.hpp': 'cpp_header',
    },
    'src/doc': {
        'Check.cpp': 'cpp_source',
        'Check.hpp': 'cpp_header',
        'DocComment.cpp': 'cpp_source',
        'DocComment.hpp': 'cpp_header',
        'Editor.cpp': 'cpp_source',
        'Editor.hpp': 'cpp_header',
        'Html.cpp': 'cpp_source',
        'Html.hpp': 'cpp_header',
        'Json.cpp': 'cpp_source',
        'Model.cpp': 'cpp_source',
        'Model.hpp': 'cpp_header',
        'SourceTexts.hpp': 'cpp_header',
    },
    'src/doc/markdown': {
        'Markdown.cpp': 'cpp_source',
        'Markdown.hpp': 'cpp_header',
        'NonPrintable.inc': 'inc_fragment',
    },
    'src/driver': {
        'ArtifactPublication.cpp': 'cpp_source',
        'ArtifactPublication.hpp': 'cpp_header',
        'ArtifactValidation.cpp': 'cpp_source',
        'ArtifactValidation.hpp': 'cpp_header',
        'BuildIdentity.cpp': 'cpp_source',
        'BuildIdentity.hpp': 'cpp_header',
        'BuildMetadata.cpp': 'cpp_source',
        'BuildMetadata.hpp': 'cpp_header',
        'CacheState.cpp': 'cpp_source',
        'CacheState.hpp': 'cpp_header',
        'CguArtifacts.hpp': 'cpp_header',
        'CheckCache.cpp': 'cpp_source',
        'CheckCache.hpp': 'cpp_header',
        'CheckedActions.cpp': 'cpp_source',
        'CheckedActions.hpp': 'cpp_header',
        'CoffCache.cpp': 'cpp_source',
        'CoffCache.hpp': 'cpp_header',
        'DaemonRequest.cpp': 'cpp_source',
        'DaemonRequest.hpp': 'cpp_header',
        'Dependencies.cpp': 'cpp_source',
        'Dependencies.hpp': 'cpp_header',
        'EmitBatch.cpp': 'cpp_source',
        'EmitBatch.hpp': 'cpp_header',
        'EmitUnit.cpp': 'cpp_source',
        'EmitUnit.hpp': 'cpp_header',
        'FileAttempt.cpp': 'cpp_source',
        'FileAttempt.hpp': 'cpp_header',
        'FileCheck.cpp': 'cpp_source',
        'FileCheck.hpp': 'cpp_header',
        'FileExport.cpp': 'cpp_source',
        'FileExport.hpp': 'cpp_header',
        'FileInvocation.cpp': 'cpp_source',
        'FileInvocation.hpp': 'cpp_header',
        'FilePlan.cpp': 'cpp_source',
        'FilePlan.hpp': 'cpp_header',
        'FileRequest.cpp': 'cpp_source',
        'FileRequest.hpp': 'cpp_header',
        'FileSession.cpp': 'cpp_source',
        'FileSession.hpp': 'cpp_header',
        'IdentityRecord.cpp': 'cpp_source',
        'IdentityRecord.hpp': 'cpp_header',
        'Information.cpp': 'cpp_source',
        'Information.hpp': 'cpp_header',
        'InputPublication.cpp': 'cpp_source',
        'InputPublication.hpp': 'cpp_header',
        'InstanceVerdict.cpp': 'cpp_source',
        'InstanceVerdict.hpp': 'cpp_header',
        'IrFaultPlan.cpp': 'cpp_source',
        'IrFaultPlan.hpp': 'cpp_header',
        'DiagnosticFixes.cpp': 'cpp_source',
        'DiagnosticFixes.hpp': 'cpp_header',
        'EmitSourceMap.cpp': 'cpp_source',
        'EmitSourceMap.hpp': 'cpp_header',
        'LayoutReport.cpp': 'cpp_source',
        'LayoutReport.hpp': 'cpp_header',
        'LinkDemands.cpp': 'cpp_source',
        'LinkDemands.hpp': 'cpp_header',
        'LinkInputs.cpp': 'cpp_source',
        'LinkInputs.hpp': 'cpp_header',
        'LinkPublication.cpp': 'cpp_source',
        'LinkPublication.hpp': 'cpp_header',
        'LinkRuntime.cpp': 'cpp_source',
        'LinkRuntime.hpp': 'cpp_header',
        'LinkStaging.cpp': 'cpp_source',
        'LinkStaging.hpp': 'cpp_header',
        'LlvmSession.cpp': 'cpp_source',
        'LlvmSession.hpp': 'cpp_header',
        'ModuleLoad.cpp': 'cpp_source',
        'ModuleLoad.hpp': 'cpp_header',
        'ModuleSession.cpp': 'cpp_source',
        'ModuleSession.hpp': 'cpp_header',
        'ModuleSnapshots.cpp': 'cpp_source',
        'ModuleSnapshots.hpp': 'cpp_header',
        'NativeCommand.cpp': 'cpp_source',
        'NativeCommand.hpp': 'cpp_header',
        'NoopProbe.cpp': 'cpp_source',
        'NoopProbe.hpp': 'cpp_header',
        'ObjectBuild.cpp': 'cpp_source',
        'ObjectBuild.hpp': 'cpp_header',
        'OutputGuard.cpp': 'cpp_source',
        'OutputGuard.hpp': 'cpp_header',
        'OutputPlan.cpp': 'cpp_source',
        'OutputPlan.hpp': 'cpp_header',
        'PanicGate.cpp': 'cpp_source',
        'PanicGate.hpp': 'cpp_header',
        'PartitionInputs.cpp': 'cpp_source',
        'PartitionInputs.hpp': 'cpp_header',
        'PartitionPlan.cpp': 'cpp_source',
        'PartitionPlan.hpp': 'cpp_header',
        'PartitionStrategy.cpp': 'cpp_source',
        'PartitionStrategy.hpp': 'cpp_header',
        'PinningReport.cpp': 'cpp_source',
        'PinningReport.hpp': 'cpp_header',
        'RequestScope.cpp': 'cpp_source',
        'RequestScope.hpp': 'cpp_header',
        'SharedDependencies.cpp': 'cpp_source',
        'SharedDependencies.hpp': 'cpp_header',
        'SnapshotPlan.cpp': 'cpp_source',
        'SnapshotPlan.hpp': 'cpp_header',
        'SummaryPlan.cpp': 'cpp_source',
        'SummaryPlan.hpp': 'cpp_header',
        'SummaryRetry.hpp': 'cpp_header',
        'WarmRecheck.cpp': 'cpp_source',
        'WarmRecheck.hpp': 'cpp_header',
        'WarmStore.cpp': 'cpp_source',
        'WarmStore.hpp': 'cpp_header',
        'link/ToolchainResolver.cpp': 'cpp_source',
        'link/ToolchainResolver.hpp': 'cpp_header',
    },
    'src/ffi': {
        'CHeader.cpp': 'cpp_source',
        'CHeader.hpp': 'cpp_header',
        'CInteropConfig.hpp': 'cpp_header',
        'bind_c/BindC.cpp': 'cpp_source',
        'bind_c/BindC.hpp': 'cpp_header',
        'bind_c/CImportCache.hpp': 'cpp_header',
        'bind_c/Cache.cpp': 'cpp_source',
        'bind_c/Cache.hpp': 'cpp_header',
        'bind_c/ClangFallback.hpp': 'cpp_header',
        'bind_c/Generator.cpp': 'cpp_source',
        'bind_c/Generator.hpp': 'cpp_header',
        'bind_c/GeneratorCom.cpp': 'cpp_source',
        'bind_c/GeneratorDecls.cpp': 'cpp_source',
        'bind_c/GeneratorMacros.cpp': 'cpp_source',
        'bind_c/GeneratorTypes.cpp': 'cpp_source',
        'bind_c/Libclang.cpp': 'cpp_source',
        'bind_c/Libclang.hpp': 'cpp_header',
        'bind_c/Manifest.cpp': 'cpp_source',
        'bind_c/Manifest.hpp': 'cpp_header',
        'bind_c/Options.cpp': 'cpp_source',
        'bind_c/Options.hpp': 'cpp_header',
        'bind_c/Overlay.cpp': 'cpp_source',
        'bind_c/Overlay.hpp': 'cpp_header',
        'bind_c/Watchdog.cpp': 'cpp_source',
        'bind_c/Watchdog.hpp': 'cpp_header',
        'bind_c/libclang.inc': 'inc_fragment',
    },
    'src/format': {
        'FormatCommand.cpp': 'cpp_source',
        'Formatter.cpp': 'cpp_source',
        'Formatter.hpp': 'cpp_header',
        'FormatterConfig.cpp': 'cpp_source',
    },
    'src/integrations': {
        'veyl/Cache.cpp': 'cpp_source',
        'veyl/Cache.hpp': 'cpp_header',
        'veyl/Deployment.cpp': 'cpp_source',
        'veyl/Manifest.cpp': 'cpp_source',
        'veyl/Manifest.hpp': 'cpp_header',
        'veyl/ModelExport.cpp': 'cpp_source',
        'veyl/ModelExport.hpp': 'cpp_header',
        'veyl/Navigation.cpp': 'cpp_source',
        'veyl/ProjectBuild.cpp': 'cpp_source',
        'veyl/ProjectBuild.hpp': 'cpp_header',
        'veyl/SymbolIndex.cpp': 'cpp_source',
        'veyl/SymbolIndex.hpp': 'cpp_header',
    },
    'src/ir': {
        'ArrayPassing.cpp': 'cpp_source',
        'ArrayPassing.hpp': 'cpp_header',
        'Builder.cpp': 'cpp_source',
        'Builder.hpp': 'cpp_header',
        'BuilderMemory.cpp': 'cpp_source',
        'BuilderModule.cpp': 'cpp_source',
        'BuilderTypes.cpp': 'cpp_source',
        'CheckedShape.cpp': 'cpp_source',
        'CheckedShape.hpp': 'cpp_header',
        'DataLayout.cpp': 'cpp_source',
        'DataLayout.hpp': 'cpp_header',
        'OperandText.cpp': 'cpp_source',
        'OperandText.hpp': 'cpp_header',
        'RecordLayout.cpp': 'cpp_source',
        'RecordLayout.hpp': 'cpp_header',
        'Reflection.cpp': 'cpp_source',
        'Reflection.hpp': 'cpp_header',
        'Sink.hpp': 'cpp_header',
        'TextSink.cpp': 'cpp_source',
        'TextSink.hpp': 'cpp_header',
        'TypeShape.cpp': 'cpp_source',
        'TypeShape.hpp': 'cpp_header',
        'TypeStorage.hpp': 'cpp_header',
    },
    'src/language': {
        'BuiltinRoles.hpp': 'cpp_header',
        'Capabilities.hpp': 'cpp_header',
        'LangItems.hpp': 'cpp_header',
        'capabilities.inc': 'inc_fragment',
        'feature_inventory.inc': 'inc_fragment',
    },
    'src/link': {
        'Archive.cpp': 'cpp_source',
        'CacheFiles.cpp': 'cpp_source',
        'CacheFiles.hpp': 'cpp_header',
        'CoffBytes.hpp': 'cpp_header',
        'CoffInspection.cpp': 'cpp_source',
        'CoffInspection.hpp': 'cpp_header',
        'CrossLinkPlan.cpp': 'cpp_source',
        'CrossLinkPlan.hpp': 'cpp_header',
        'DevDeps.cpp': 'cpp_source',
        'DevDeps.hpp': 'cpp_header',
        'DevIndex.cpp': 'cpp_source',
        'DevIndex.hpp': 'cpp_header',
        'DevPartition.cpp': 'cpp_source',
        'DevPartition.hpp': 'cpp_header',
        'DevRetention.cpp': 'cpp_source',
        'DevRetention.hpp': 'cpp_header',
        'ElfInspection.cpp': 'cpp_source',
        'ElfInspection.hpp': 'cpp_header',
        'FlagMatch.hpp': 'cpp_header',
        'LinkOptions.cpp': 'cpp_source',
        'LinkOptions.hpp': 'cpp_header',
        'LinkPlan.cpp': 'cpp_source',
        'LinkPlan.hpp': 'cpp_header',
        'Metadata.cpp': 'cpp_source',
        'ParseDecimal.hpp': 'cpp_header',
        'ResponseFile.cpp': 'cpp_source',
        'ResponseFile.hpp': 'cpp_header',
        'SortUnique.hpp': 'cpp_header',
        'StdBundle.cpp': 'cpp_source',
        'StdBundle.hpp': 'cpp_header',
        'ThinLto.cpp': 'cpp_source',
        'ThinLto.hpp': 'cpp_header',
        'VendorNotices.cpp': 'cpp_source',
        'VendorNotices.hpp': 'cpp_header',
        'WindowsCtor.cpp': 'cpp_source',
        'WindowsCtor.hpp': 'cpp_header',
    },
    'src/lint': {
        'ApiStandardRules.cpp': 'cpp_source',
        'ApiStandardRules.hpp': 'cpp_header',
        'CallableHygiene.cpp': 'cpp_source',
        'CallableHygiene.hpp': 'cpp_header',
        'DeclarationRules.cpp': 'cpp_source',
        'DeclarationRules.hpp': 'cpp_header',
        'IntegerBounds.cpp': 'cpp_source',
        'IntegerBounds.hpp': 'cpp_header',
        'Lint.hpp': 'cpp_header',
        'LocalUses.cpp': 'cpp_source',
        'LocalUses.hpp': 'cpp_header',
        'OoSyntaxMigration.cpp': 'cpp_source',
        'OoSyntaxMigration.hpp': 'cpp_header',
        'SafetyComments.cpp': 'cpp_source',
        'SafetyComments.hpp': 'cpp_header',
        'SourceIndex.cpp': 'cpp_source',
        'SourceIndex.hpp': 'cpp_header',
        'StatementChecks.cpp': 'cpp_source',
        'StatementChecks.hpp': 'cpp_header',
        'UnitDeclarations.cpp': 'cpp_source',
        'UnitDeclarations.hpp': 'cpp_header',
        'UnitRules.cpp': 'cpp_source',
        'UnitRules.hpp': 'cpp_header',
    },
    'src/lowering': {
        'Abi.cpp': 'cpp_source',
        'AggregateCreation.cpp': 'cpp_source',
        'AggregateProof.cpp': 'cpp_source',
        'AggregateProof.hpp': 'cpp_header',
        'Arch.cpp': 'cpp_source',
        'Async.cpp': 'cpp_source',
        'Backend.hpp': 'cpp_header',
        'CAbi.cpp': 'cpp_source',
        'CallResolution.cpp': 'cpp_source',
        'CallThunks.cpp': 'cpp_source',
        'CopyBudget.cpp': 'cpp_source',
        'CopyBudget.hpp': 'cpp_header',
        'DebugTypes.cpp': 'cpp_source',
        'Definitions.cpp': 'cpp_source',
        'DropHelpers.cpp': 'cpp_source',
        'Expressions.cpp': 'cpp_source',
        'FunctionState.cpp': 'cpp_source',
        'LoopProof.cpp': 'cpp_source',
        'LoopProof.hpp': 'cpp_header',
        'Matching.cpp': 'cpp_source',
        'MathFast.cpp': 'cpp_source',
        'ModuleEmission.cpp': 'cpp_source',
        'NumericOperations.cpp': 'cpp_source',
        'PointerAtomics.cpp': 'cpp_source',
        'RangeProof.cpp': 'cpp_source',
        'RangeProof.hpp': 'cpp_header',
        'References.cpp': 'cpp_source',
        'SafeOptConfig.hpp': 'cpp_header',
        'Simd.cpp': 'cpp_source',
        'SourcePaths.cpp': 'cpp_source',
        'SourcePaths.hpp': 'cpp_header',
        'Statements.cpp': 'cpp_source',
        'TextEmission.cpp': 'cpp_source',
        'TextEmission.hpp': 'cpp_header',
        'Types.cpp': 'cpp_source',
        'api/Emit.hpp': 'cpp_header',
        'api/ErrorTraces.cpp': 'cpp_source',
        'api/ErrorTraces.hpp': 'cpp_header',
        'api/Lower.hpp': 'cpp_header',
        'api/Options.hpp': 'cpp_header',
    },
    'src/lsp': {
        'ActionsAnalysis.cpp': 'cpp_source',
        'ActionsInternal.hpp': 'cpp_header',
        'ActionsQuickFix.cpp': 'cpp_source',
        'ActionsRefactor.cpp': 'cpp_source',
        'Bounds.hpp': 'cpp_header',
        'CompletionCandidates.cpp': 'cpp_source',
        'CompletionInternal.hpp': 'cpp_header',
        'CompletionProbes.cpp': 'cpp_source',
        'CompletionSlots.cpp': 'cpp_source',
        'Diagnostics.cpp': 'cpp_source',
        'Docs.cpp': 'cpp_source',
        'Docs.hpp': 'cpp_header',
        'DocumentAnalysis.cpp': 'cpp_source',
        'DocumentCache.cpp': 'cpp_source',
        'Documents.cpp': 'cpp_source',
        'Documents.hpp': 'cpp_header',
        'DocumentsInternal.hpp': 'cpp_header',
        'FeaturesActions.cpp': 'cpp_source',
        'FeaturesBuiltins.cpp': 'cpp_source',
        'FeaturesCompletion.cpp': 'cpp_source',
        'FeaturesFormat.cpp': 'cpp_source',
        'ActionsRefactor.hpp': 'cpp_header',
        'FeaturesCodeLens.cpp': 'cpp_source',
        'FeaturesCodeLens.hpp': 'cpp_header',
        'FeaturesHierarchy.cpp': 'cpp_source',
        'FeaturesHierarchy.hpp': 'cpp_header',
        'FeaturesTypeHierarchy.cpp': 'cpp_source',
        'FeaturesTypeHierarchy.hpp': 'cpp_header',
        'FeaturesHints.cpp': 'cpp_source',
        'FeaturesNavigation.cpp': 'cpp_source',
        'FeaturesRename.cpp': 'cpp_source',
        'FeaturesSignature.cpp': 'cpp_source',
        'FeaturesStructure.cpp': 'cpp_source',
        'FeaturesSymbols.cpp': 'cpp_source',
        'FeaturesSystems.cpp': 'cpp_source',
        'FeaturesTokens.cpp': 'cpp_source',
        'FeaturesWorkspace.cpp': 'cpp_source',
        'IntervalIndex.cpp': 'cpp_source',
        'IntervalIndex.hpp': 'cpp_header',
        'LanguageServer.hpp': 'cpp_header',
        'NavigationConformance.cpp': 'cpp_source',
        'NavigationConformance.hpp': 'cpp_header',
        'NavigationGenerics.cpp': 'cpp_source',
        'NavigationGenerics.hpp': 'cpp_header',
        'NavigationOwnership.cpp': 'cpp_source',
        'NavigationOwnership.hpp': 'cpp_header',
        'NavigationSites.cpp': 'cpp_source',
        'Positions.cpp': 'cpp_source',
        'Positions.hpp': 'cpp_header',
        'ProjectNavigation.hpp': 'cpp_header',
        'Protocol.cpp': 'cpp_source',
        'Protocol.hpp': 'cpp_header',
        'ReviewedEdit.hpp': 'cpp_header',
        'Server.cpp': 'cpp_source',
        'Server.hpp': 'cpp_header',
        'Systems.hpp': 'cpp_header',
        'TextScan.cpp': 'cpp_source',
        'TextScan.hpp': 'cpp_header',
        'Transport.cpp': 'cpp_source',
        'Transport.hpp': 'cpp_header',
        'Worker.cpp': 'cpp_source',
        'Worker.hpp': 'cpp_header',
        'Workspace.cpp': 'cpp_source',
        'Workspace.hpp': 'cpp_header',
        'WorkspaceCache.cpp': 'cpp_source',
        'WorkspaceCache.hpp': 'cpp_header',
        'WorkspaceEdit.cpp': 'cpp_source',
        'WorkspaceEdit.hpp': 'cpp_header',
        'storage/CheckedDependencies.cpp': 'cpp_source',
        'storage/IndexStorage.cpp': 'cpp_source',
        'storage/CheckedDependencies.hpp': 'cpp_header',
        'storage/IndexStorage.hpp': 'cpp_header',
        'internal/Formatter.cpp': 'cpp_source',
        'internal/ProjectContext.cpp': 'cpp_source',
        'internal/ProjectContext.hpp': 'cpp_header',
    },
    'src/model': {
        'Annotation.hpp': 'cpp_header',
        'Arena.cpp': 'cpp_source',
        'Arena.hpp': 'cpp_header',
        'Ast.hpp': 'cpp_header',
        'BodyChecks.hpp': 'cpp_header',
        'BodyEffects.cpp': 'cpp_source',
        'BodyEffects.hpp': 'cpp_header',
        'BodySummaries.cpp': 'cpp_source',
        'BodySummaries.hpp': 'cpp_header',
        'BodySummary.hpp': 'cpp_header',
        'BorrowTraits.hpp': 'cpp_header',
        'Clone.hpp': 'cpp_header',
        'Declarations.hpp': 'cpp_header',
        'DeferredChecks.hpp': 'cpp_header',
        'Display.hpp': 'cpp_header',
        'Function.hpp': 'cpp_header',
        'GenericParam.hpp': 'cpp_header',
        'Interface.hpp': 'cpp_header',
        'LanguageMode.hpp': 'cpp_header',
        'LinkName.hpp': 'cpp_header',
        'Module.hpp': 'cpp_header',
        'Program.hpp': 'cpp_header',
        'Projection.hpp': 'cpp_header',
        'QualifiedMember.hpp': 'cpp_header',
        'ReturnMove.hpp': 'cpp_header',
        'StatementQueries.cpp': 'cpp_source',
        'StatementQueries.hpp': 'cpp_header',
        'StorageLayout.hpp': 'cpp_header',
        'StorePlan.hpp': 'cpp_header',
        'SummaryStale.hpp': 'cpp_header',
        'SurfaceHash.hpp': 'cpp_header',
        'TestFilter.hpp': 'cpp_header',
        'Traits.hpp': 'cpp_header',
        'Type.cpp': 'cpp_source',
        'Type.hpp': 'cpp_header',
        'TypeDecoding.cpp': 'cpp_source',
        'TypeDisplay.cpp': 'cpp_source',
        'TypeEncoding.cpp': 'cpp_source',
        'TypeEncoding.hpp': 'cpp_header',
        'TypeFacts.hpp': 'cpp_header',
        'TypeIdentity.cpp': 'cpp_source',
        'TypeIdentity.hpp': 'cpp_header',
        'TypeName.hpp': 'cpp_header',
        'Unit.hpp': 'cpp_header',
        'WideConstant.cpp': 'cpp_source',
        'WideConstant.hpp': 'cpp_header',
        'WideDecimal.hpp': 'cpp_header',
    },
    'src/modules': {
        'Candidate.hpp': 'cpp_header',
        'Discovery.cpp': 'cpp_source',
        'Discovery.hpp': 'cpp_header',
        'EmbeddedInputs.cpp': 'cpp_source',
        'EmbeddedInputs.hpp': 'cpp_header',
        'Exports.cpp': 'cpp_source',
        'ImportCandidates.cpp': 'cpp_source',
        'ImportCandidates.hpp': 'cpp_header',
        'ImportWalk.cpp': 'cpp_source',
        'InputLog.hpp': 'cpp_header',
        'Load.hpp': 'cpp_header',
        'LoadObserver.hpp': 'cpp_header',
        'Loader.hpp': 'cpp_header',
        'OpenUnit.cpp': 'cpp_source',
        'PackageSpelling.cpp': 'cpp_source',
        'PathScope.hpp': 'cpp_header',
        'Paths.cpp': 'cpp_source',
        'Prefetch.cpp': 'cpp_source',
        'SnapshotProvider.hpp': 'cpp_header',
        'SourcePlan.cpp': 'cpp_source',
        'SourcePlan.hpp': 'cpp_header',
        'SourceProvider.hpp': 'cpp_header',
    },
    'src/package': {
        'AccessPolicy.cpp': 'cpp_source',
        'AccessPolicy.hpp': 'cpp_header',
        'Add.cpp': 'cpp_source',
        'Add.hpp': 'cpp_header',
        'CImportTable.cpp': 'cpp_source',
        'CImportTable.hpp': 'cpp_header',
        'CImports.cpp': 'cpp_source',
        'CImports.hpp': 'cpp_header',
        'CInputs.hpp': 'cpp_header',
        'CInteropTable.cpp': 'cpp_source',
        'CInteropTable.hpp': 'cpp_header',
        'CSourceLock.cpp': 'cpp_source',
        'CSourceLock.hpp': 'cpp_header',
        'CSourceTable.cpp': 'cpp_source',
        'CSourceTable.hpp': 'cpp_header',
        'CoffRuntime.cpp': 'cpp_source',
        'CoffRuntime.hpp': 'cpp_header',
        'DependencyChoice.hpp': 'cpp_header',
        'Diagnostic.cpp': 'cpp_source',
        'Diagnostic.hpp': 'cpp_header',
        'Discovery.hpp': 'cpp_header',
        'Document.cpp': 'cpp_source',
        'Document.hpp': 'cpp_header',
        'Error.hpp': 'cpp_header',
        'Features.cpp': 'cpp_source',
        'Features.hpp': 'cpp_header',
        'GraphChecks.cpp': 'cpp_source',
        'GraphChecks.hpp': 'cpp_header',
        'LinkInputs.cpp': 'cpp_source',
        'LinkInputs.hpp': 'cpp_header',
        'LockFormat.cpp': 'cpp_source',
        'LockFormat.hpp': 'cpp_header',
        'LockWriter.cpp': 'cpp_source',
        'LockWriter.hpp': 'cpp_header',
        'Manifest.cpp': 'cpp_source',
        'Manifest.hpp': 'cpp_header',
        'ManifestPathOptions.cpp': 'cpp_source',
        'ManifestPathOptions.hpp': 'cpp_header',
        'ManifestSection.cpp': 'cpp_source',
        'ManifestSection.hpp': 'cpp_header',
        'PackageGraph.hpp': 'cpp_header',
        'PanicPolicy.hpp': 'cpp_header',
        'Paths.cpp': 'cpp_source',
        'Paths.hpp': 'cpp_header',
        'Pins.cpp': 'cpp_source',
        'Pins.hpp': 'cpp_header',
        'Resolve.cpp': 'cpp_source',
        'Resolve.hpp': 'cpp_header',
        'ResolveFresh.cpp': 'cpp_source',
        'ResolveFresh.hpp': 'cpp_header',
        'ResolveLocked.cpp': 'cpp_source',
        'ResolveLocked.hpp': 'cpp_header',
        'SourceWalk.cpp': 'cpp_source',
        'SourceWalk.hpp': 'cpp_header',
        'Workspace.cpp': 'cpp_source',
        'Workspace.hpp': 'cpp_header',
        'git/Internal.hpp': 'cpp_header',
        'git/Process.cpp': 'cpp_source',
        'git/SemVer.cpp': 'cpp_source',
        'git/Validation.cpp': 'cpp_source',
        'registry/Auth.cpp': 'cpp_source',
        'registry/Common.hpp': 'cpp_header',
        'registry/Fetch.cpp': 'cpp_source',
        'registry/GzipCodec.cpp': 'cpp_source',
        'registry/GzipCodec.hpp': 'cpp_header',
        'registry/HttpClient.cpp': 'cpp_source',
        'registry/HttpClient.hpp': 'cpp_header',
        'registry/NativeHttp.cpp': 'cpp_source',
        'registry/NativeHttp.hpp': 'cpp_header',
        'registry/Publish.cpp': 'cpp_source',
        'registry/TarArchive.cpp': 'cpp_source',
        'registry/TarArchive.hpp': 'cpp_header',
    },
    'src/partition': {
        'AsyncInstance.cpp': 'cpp_source',
        'BodySharing.cpp': 'cpp_source',
        'BodySharing.hpp': 'cpp_header',
        'CloneExpression.cpp': 'cpp_source',
        'CloneMatch.cpp': 'cpp_source',
        'CloneStatement.cpp': 'cpp_source',
        'ClosureDispatch.cpp': 'cpp_source',
        'CodegenUnits.cpp': 'cpp_source',
        'CodegenUnits.hpp': 'cpp_header',
        'ConcreteExpansion.cpp': 'cpp_source',
        'ConstStructFold.hpp': 'cpp_header',
        'CreateInstance.cpp': 'cpp_source',
        'CrossUnit.cpp': 'cpp_source',
        'CrossUnit.hpp': 'cpp_header',
        'CrossUnitCost.cpp': 'cpp_source',
        'CrossUnitCost.hpp': 'cpp_header',
        'DemandGraph.cpp': 'cpp_source',
        'DemandGraph.hpp': 'cpp_header',
        'ExpandedAsync.hpp': 'cpp_header',
        'ExpandingGenerics.cpp': 'cpp_source',
        'ExpandingGenerics.hpp': 'cpp_header',
        'FinishExpression.cpp': 'cpp_source',
        'InstanceCounters.hpp': 'cpp_header',
        'InstanceMemo.hpp': 'cpp_header',
        'InstanceOrigins.cpp': 'cpp_source',
        'InstanceOrigins.hpp': 'cpp_header',
        'InstancePlan.cpp': 'cpp_source',
        'InstancePlan.hpp': 'cpp_header',
        'InstanceQueries.cpp': 'cpp_source',
        'InstanceQueries.hpp': 'cpp_header',
        'InstanceRecheck.cpp': 'cpp_source',
        'InstanceRecheck.hpp': 'cpp_header',
        'InstanceShards.cpp': 'cpp_source',
        'InstanceShards.hpp': 'cpp_header',
        'InstanceVerdict.cpp': 'cpp_source',
        'InstanceVerdict.hpp': 'cpp_header',
        'InstanceWalk.hpp': 'cpp_header',
        'Instantiator.cpp': 'cpp_source',
        'Instantiator.hpp': 'cpp_header',
        'Memo.hpp': 'cpp_header',
        'MemoCapture.cpp': 'cpp_source',
        'MemoClone.cpp': 'cpp_source',
        'MemoReplay.cpp': 'cpp_source',
        'MemoTemplate.cpp': 'cpp_source',
        'MemoTemplate.hpp': 'cpp_header',
        'MemoWorkers.cpp': 'cpp_source',
        'MemoWorkers.hpp': 'cpp_header',
        'MetaFields.cpp': 'cpp_source',
        'MetaMethods.cpp': 'cpp_source',
        'MetaResolution.cpp': 'cpp_source',
        'MethodResolution.cpp': 'cpp_source',
        'PanicGraph.cpp': 'cpp_source',
        'PanicGraph.hpp': 'cpp_header',
        'Partition.hpp': 'cpp_header',
        'QueryIndex.cpp': 'cpp_source',
        'QueryIndex.hpp': 'cpp_header',
        'ReachEdges.cpp': 'cpp_source',
        'ReachWalk.hpp': 'cpp_header',
        'Reachability.cpp': 'cpp_source',
        'Reachability.hpp': 'cpp_header',
        'SpecializationDedup.cpp': 'cpp_source',
        'SpecializationDedup.hpp': 'cpp_header',
        'SpecializationStats.hpp': 'cpp_header',
        'Substitution.cpp': 'cpp_source',
        'VerdictContract.cpp': 'cpp_source',
        'VerdictContract.hpp': 'cpp_header',
        'VerdictDependencies.cpp': 'cpp_source',
        'VerdictDependencies.hpp': 'cpp_header',
        'VerdictFields.hpp': 'cpp_header',
        'VerdictInputs.cpp': 'cpp_source',
        'VerdictInputs.hpp': 'cpp_header',
        'VerdictLayout.cpp': 'cpp_source',
    },
    'src/platform': {
        'CacheLocation.cpp': 'cpp_source',
        'CacheLocation.hpp': 'cpp_header',
        'Crash.cpp': 'cpp_source',
        'Crash.hpp': 'cpp_header',
        'Environment.cpp': 'cpp_source',
        'Environment.hpp': 'cpp_header',
        'FaultLine.cpp': 'cpp_source',
        'FaultLine.hpp': 'cpp_header',
        'FileLock.cpp': 'cpp_source',
        'FileLock.hpp': 'cpp_header',
        'FileStat.cpp': 'cpp_source',
        'FileStat.hpp': 'cpp_header',
        'Files.cpp': 'cpp_source',
        'Files.hpp': 'cpp_header',
        'InputLimits.cpp': 'cpp_source',
        'InputLimits.hpp': 'cpp_header',
        'O1Pipeline.cpp': 'cpp_source',
        'O1Pipeline.hpp': 'cpp_header',
        'ProcessCapture.cpp': 'cpp_source',
        'ProcessTuning.cpp': 'cpp_source',
        'ProcessTuning.hpp': 'cpp_header',
        'Subprocess.cpp': 'cpp_source',
        'Subprocess.hpp': 'cpp_header',
        'ToolState.cpp': 'cpp_source',
        'ToolState.hpp': 'cpp_header',
        'VendorCatalog.cpp': 'cpp_source',
        'VendorCatalog.hpp': 'cpp_header',
    },
    'src/protocol': {
        'Json.cpp': 'cpp_source',
        'Json.hpp': 'cpp_header',
    },
    'src/query': {
        'ApiCommand.cpp': 'cpp_source',
        'ApiCommand.hpp': 'cpp_header',
        'Bundle.cpp': 'cpp_source',
        'Bundle.hpp': 'cpp_header',
        'ContextCommand.cpp': 'cpp_source',
        'ContextCommand.hpp': 'cpp_header',
        'ExamplesCommand.cpp': 'cpp_source',
        'ExamplesCommand.hpp': 'cpp_header',
        'ExplainJson.cpp': 'cpp_source',
        'ExplainJson.hpp': 'cpp_header',
        'GuideCommand.cpp': 'cpp_source',
        'GuideCommand.hpp': 'cpp_header',
        'LanguageSelect.cpp': 'cpp_source',
        'LanguageSelect.hpp': 'cpp_header',
        'ProjectQuery.cpp': 'cpp_source',
        'ProjectQuery.hpp': 'cpp_header',
        'QueryJson.cpp': 'cpp_source',
        'QueryJson.hpp': 'cpp_header',
        'QueryTypes.hpp': 'cpp_header',
        'SearchCommand.cpp': 'cpp_source',
        'SearchCommand.hpp': 'cpp_header',
        'SymbolExtract.cpp': 'cpp_source',
        'SymbolExtract.hpp': 'cpp_header',
        'SymbolModel.cpp': 'cpp_source',
        'SymbolModel.hpp': 'cpp_header',
        'SymbolSearch.cpp': 'cpp_source',
        'SymbolSearch.hpp': 'cpp_header',
    },
    'src/sema': {
        'AssociatedTypes.cpp': 'cpp_source',
        'AssociatedTypes.hpp': 'cpp_header',
        'CheckProgram.hpp': 'cpp_header',
        'CheckerInternal.hpp': 'cpp_header',
        'Context.cpp': 'cpp_source',
        'Context.hpp': 'cpp_header',
        'DeclarationIndex.cpp': 'cpp_source',
        'DeclarationIndex.hpp': 'cpp_header',
        'GpuLayout.cpp': 'cpp_source',
        'GpuLayout.hpp': 'cpp_header',
        'ImportedSymbols.cpp': 'cpp_source',
        'ImportedSymbols.hpp': 'cpp_header',
        'InstanceTypes.cpp': 'cpp_source',
        'InstanceTypes.hpp': 'cpp_header',
        'Linear.cpp': 'cpp_source',
        'Linear.hpp': 'cpp_header',
        'LookupDiagnostics.cpp': 'cpp_source',
        'LookupDiagnostics.hpp': 'cpp_header',
        'MemberLookup.cpp': 'cpp_source',
        'MemberLookup.hpp': 'cpp_header',
        'NameLookup.cpp': 'cpp_source',
        'NameLookup.hpp': 'cpp_header',
        'ReceiverKind.hpp': 'cpp_header',
        'ReceiverView.hpp': 'cpp_header',
        'Reflection.hpp': 'cpp_header',
        'Substitution.hpp': 'cpp_header',
        'Visibility.cpp': 'cpp_source',
        'Visibility.hpp': 'cpp_header',
        'async/AsyncFrame.cpp': 'cpp_source',
        'async/AsyncInternal.hpp': 'cpp_header',
        'async/AsyncLifting.cpp': 'cpp_source',
        'async/AsyncQueries.cpp': 'cpp_source',
        'body/AsyncOperations.cpp': 'cpp_source',
        'body/AsyncOperations.hpp': 'cpp_header',
        'body/BindingScopes.hpp': 'cpp_header',
        'body/BorrowedResults.cpp': 'cpp_source',
        'body/BorrowedResults.hpp': 'cpp_header',
        'body/ClosureBorrows.cpp': 'cpp_source',
        'body/ClosureBorrows.hpp': 'cpp_header',
        'body/ClosureContext.cpp': 'cpp_source',
        'body/ClosureContext.hpp': 'cpp_header',
        'body/ClosureRewrite.cpp': 'cpp_source',
        'body/ClosureRewrite.hpp': 'cpp_header',
        'body/ClosureScan.cpp': 'cpp_source',
        'body/ClosureScan.hpp': 'cpp_header',
        'body/ClosureScope.cpp': 'cpp_source',
        'body/ClosureScope.hpp': 'cpp_header',
        'body/Completion.cpp': 'cpp_source',
        'body/Completion.hpp': 'cpp_header',
        'body/DeclarationOwner.cpp': 'cpp_source',
        'body/DeclarationOwner.hpp': 'cpp_header',
        'body/Destructure.cpp': 'cpp_source',
        'body/Destructure.hpp': 'cpp_header',
        'body/Dispatch.hpp': 'cpp_header',
        'body/EditorLinks.cpp': 'cpp_source',
        'body/EditorLinks.hpp': 'cpp_header',
        'body/Exhaustiveness.cpp': 'cpp_source',
        'body/Exhaustiveness.hpp': 'cpp_header',
        'body/FunctionContext.hpp': 'cpp_header',
        'body/InstanceRequest.hpp': 'cpp_header',
        'body/IntegerFolding.cpp': 'cpp_source',
        'body/IntegerFolding.hpp': 'cpp_header',
        'body/IntrinsicMethods.cpp': 'cpp_source',
        'body/IntrinsicMethods.hpp': 'cpp_header',
        'body/LinearUse.cpp': 'cpp_source',
        'body/LinearUse.hpp': 'cpp_header',
        'body/LocalTypes.cpp': 'cpp_source',
        'body/LocalTypes.hpp': 'cpp_header',
        'body/MatchIntervals.cpp': 'cpp_source',
        'body/MatchIntervals.hpp': 'cpp_header',
        'body/Materialize.cpp': 'cpp_source',
        'body/Materialize.hpp': 'cpp_header',
        'body/Merge.cpp': 'cpp_source',
        'body/Merge.hpp': 'cpp_header',
        'body/NumericLiterals.cpp': 'cpp_source',
        'body/NumericLiterals.hpp': 'cpp_header',
        'body/PatternValues.cpp': 'cpp_source',
        'body/PatternValues.hpp': 'cpp_header',
        'body/References.cpp': 'cpp_source',
        'body/References.hpp': 'cpp_header',
        'body/Result.hpp': 'cpp_header',
        'body/RunStats.hpp': 'cpp_header',
        'body/Schedule.cpp': 'cpp_source',
        'body/Schedule.hpp': 'cpp_header',
        'body/Symbols.cpp': 'cpp_source',
        'body/Symbols.hpp': 'cpp_header',
        'body/TaskPlan.cpp': 'cpp_source',
        'body/TaskPlan.hpp': 'cpp_header',
        'body/WaveDiagnostics.cpp': 'cpp_source',
        'body/WaveDiagnostics.hpp': 'cpp_header',
        'body/WorkerContext.hpp': 'cpp_header',
        'body/WorkerOutcome.cpp': 'cpp_source',
        'body/WorkerOutcome.hpp': 'cpp_header',
        'capability/FormulaGraph.cpp': 'cpp_source',
        'capability/FormulaGraph.hpp': 'cpp_header',
        'capability/InstanceTraits.cpp': 'cpp_source',
        'capability/InstanceTraits.hpp': 'cpp_header',
        'capability/TemplateFormulas.cpp': 'cpp_source',
        'capability/TemplateFormulas.hpp': 'cpp_header',
        'check/ArrayAndAsync.cpp': 'cpp_source',
        'check/BodyScheduling.cpp': 'cpp_source',
        'check/BuiltinsAndPrimitives.cpp': 'cpp_source',
        'check/CallDefaults.hpp': 'cpp_header',
        'check/ClosuresAndCoercions.cpp': 'cpp_source',
        'check/ConstantsAndStatics.cpp': 'cpp_source',
        'check/ExpressionChecking.cpp': 'cpp_source',
        'check/GenericCalls.cpp': 'cpp_source',
        'check/InterfaceCoercion.cpp': 'cpp_source',
        'check/Interpolation.cpp': 'cpp_source',
        'check/MatchChecking.cpp': 'cpp_source',
        'check/MetaAndMemory.cpp': 'cpp_source',
        'check/MethodLookup.cpp': 'cpp_source',
        'check/NumericAndSimd.cpp': 'cpp_source',
        'check/OperatorsAndHints.cpp': 'cpp_source',
        'check/StatementChecking.cpp': 'cpp_source',
        'check/TargetIntrinsics.cpp': 'cpp_source',
        'check/TypeHints.cpp': 'cpp_source',
        'conformance/AssociatedChecks.cpp': 'cpp_source',
        'conformance/AssociatedChecks.hpp': 'cpp_header',
        'conformance/AssociatedConstants.cpp': 'cpp_source',
        'conformance/AssociatedConstants.hpp': 'cpp_header',
        'conformance/DefaultMethods.cpp': 'cpp_source',
        'conformance/DefaultMethods.hpp': 'cpp_header',
        'conformance/Delegation.cpp': 'cpp_source',
        'conformance/Delegation.hpp': 'cpp_header',
        'conformance/InterfaceGraph.cpp': 'cpp_source',
        'conformance/InterfaceGraph.hpp': 'cpp_header',
        'conformance/InterfaceResolution.cpp': 'cpp_source',
        'conformance/InterfaceResolution.hpp': 'cpp_header',
        'conformance/Registration.cpp': 'cpp_source',
        'conformance/Registration.hpp': 'cpp_header',
        'conformance/Requirements.cpp': 'cpp_source',
        'conformance/Requirements.hpp': 'cpp_header',
        'conformance/Rules.cpp': 'cpp_source',
        'conformance/Rules.hpp': 'cpp_header',
        'conformance/Targets.cpp': 'cpp_source',
        'conformance/Targets.hpp': 'cpp_header',
        'const_eval/Internal.hpp': 'cpp_header',
        'const_eval/Machine.cpp': 'cpp_source',
        'const_eval/MetaEval.cpp': 'cpp_source',
        'const_eval/SubsetCheck.cpp': 'cpp_source',
        'effects/Capture.hpp': 'cpp_header',
        'effects/Decode.cpp': 'cpp_source',
        'effects/Record.cpp': 'cpp_source',
        'effects/Record.hpp': 'cpp_header',
        'effects/Replay.cpp': 'cpp_source',
        'effects/Replay.hpp': 'cpp_header',
        'generics/Bindings.cpp': 'cpp_source',
        'generics/Bindings.hpp': 'cpp_header',
        'generics/BoundDiagnostics.cpp': 'cpp_source',
        'generics/BoundDiagnostics.hpp': 'cpp_header',
        'generics/Bounds.cpp': 'cpp_source',
        'generics/Bounds.hpp': 'cpp_header',
        'generics/CallableBounds.cpp': 'cpp_source',
        'generics/CallableBounds.hpp': 'cpp_header',
        'generics/ConcreteCalls.cpp': 'cpp_source',
        'generics/ConcreteCalls.hpp': 'cpp_header',
        'generics/ConstArguments.cpp': 'cpp_source',
        'generics/ConstArguments.hpp': 'cpp_header',
        'generics/ConstEvaluation.cpp': 'cpp_source',
        'generics/ConstEvaluation.hpp': 'cpp_header',
        'generics/ConstForTarget.hpp': 'cpp_header',
        'generics/InstanceBorrows.cpp': 'cpp_source',
        'generics/InstanceBorrows.hpp': 'cpp_header',
        'generics/InstanceBounds.cpp': 'cpp_source',
        'generics/InstanceBounds.hpp': 'cpp_header',
        'generics/Instantiate.cpp': 'cpp_source',
        'generics/InterfaceBounds.cpp': 'cpp_source',
        'generics/InterfaceBounds.hpp': 'cpp_header',
        'generics/MarkerBounds.cpp': 'cpp_source',
        'generics/MarkerBounds.hpp': 'cpp_header',
        'generics/Owner.cpp': 'cpp_source',
        'generics/Owner.hpp': 'cpp_header',
        'generics/ParameterLookup.cpp': 'cpp_source',
        'generics/ParameterLookup.hpp': 'cpp_header',
        'generics/Parameters.cpp': 'cpp_source',
        'generics/Parameters.hpp': 'cpp_header',
        'generics/PlainBounds.cpp': 'cpp_source',
        'generics/PlainBounds.hpp': 'cpp_header',
        'generics/SelfTypes.cpp': 'cpp_source',
        'generics/SelfTypes.hpp': 'cpp_header',
        'generics/SettleInstances.cpp': 'cpp_source',
        'generics/SettleInstances.hpp': 'cpp_header',
        'generics/StorePlan.cpp': 'cpp_source',
        'generics/StorePlan.hpp': 'cpp_header',
        'generics/StructuralBounds.cpp': 'cpp_source',
        'generics/StructuralBounds.hpp': 'cpp_header',
        'generics/TypeParameters.hpp': 'cpp_header',
        'generics/VerdictBypass.cpp': 'cpp_source',
        'generics/VerdictBypass.hpp': 'cpp_header',
        'incremental/BodyCompatibility.cpp': 'cpp_source',
        'incremental/BodyCompatibility.hpp': 'cpp_header',
        'incremental/CheckDirtyBodies.hpp': 'cpp_header',
        'incremental/RecheckRoot.cpp': 'cpp_source',
        'incremental/StageBodies.cpp': 'cpp_source',
        'incremental/StageBodies.hpp': 'cpp_header',
        'inference/Evidence.hpp': 'cpp_header',
        'inference/ExpectedType.hpp': 'cpp_header',
        'inference/Explain.cpp': 'cpp_source',
        'inference/Explain.hpp': 'cpp_header',
        'inference/NumericPolicy.cpp': 'cpp_source',
        'inference/NumericPolicy.hpp': 'cpp_header',
        'inference/Obligations.cpp': 'cpp_source',
        'inference/Obligations.hpp': 'cpp_header',
        'inference/SlotIndex.cpp': 'cpp_source',
        'inference/SlotIndex.hpp': 'cpp_header',
        'inference/Unify.cpp': 'cpp_source',
        'inference/Unify.hpp': 'cpp_header',
        'inference/WorkBudget.hpp': 'cpp_header',
        'passes/AnnotationDeclarations.cpp': 'cpp_source',
        'passes/AnnotationDeclarations.hpp': 'cpp_header',
        'passes/BodySignatures.cpp': 'cpp_source',
        'passes/BodySignatures.hpp': 'cpp_header',
        'passes/CSignatures.cpp': 'cpp_source',
        'passes/CSignatures.hpp': 'cpp_header',
        'passes/CSymbols.cpp': 'cpp_source',
        'passes/CSymbols.hpp': 'cpp_header',
        'passes/CapabilityPromises.cpp': 'cpp_source',
        'passes/CapabilityPromises.hpp': 'cpp_header',
        'passes/ConformanceDeclarations.cpp': 'cpp_source',
        'passes/ConformanceDeclarations.hpp': 'cpp_header',
        'passes/DeclarationRecovery.cpp': 'cpp_source',
        'passes/DeclarationRecovery.hpp': 'cpp_header',
        'passes/Declare.cpp': 'cpp_source',
        'passes/Declare.hpp': 'cpp_header',
        'passes/DeferredAssertions.cpp': 'cpp_source',
        'passes/DeferredAssertions.hpp': 'cpp_header',
        'passes/Deprecation.cpp': 'cpp_source',
        'passes/Deprecation.hpp': 'cpp_header',
        'passes/DeprecationScope.hpp': 'cpp_header',
        'passes/DistinctTypes.cpp': 'cpp_source',
        'passes/DistinctTypes.hpp': 'cpp_header',
        'passes/ErrorWraps.cpp': 'cpp_source',
        'passes/ErrorWraps.hpp': 'cpp_header',
        'passes/FunctionSignatures.cpp': 'cpp_source',
        'passes/FunctionSignatures.hpp': 'cpp_header',
        'passes/GlobalSignatures.cpp': 'cpp_source',
        'passes/GlobalSignatures.hpp': 'cpp_header',
        'passes/InterfaceSignatures.cpp': 'cpp_source',
        'passes/InterfaceSignatures.hpp': 'cpp_header',
        'passes/LanguageItems.cpp': 'cpp_source',
        'passes/LanguageItems.hpp': 'cpp_header',
        'passes/LayoutDirectives.cpp': 'cpp_source',
        'passes/LayoutDirectives.hpp': 'cpp_header',
        'passes/Layouts.cpp': 'cpp_source',
        'passes/Layouts.hpp': 'cpp_header',
        'passes/MarkerDeclarations.cpp': 'cpp_source',
        'passes/MarkerDeclarations.hpp': 'cpp_header',
        'passes/MarkerOverrides.cpp': 'cpp_source',
        'passes/MarkerOverrides.hpp': 'cpp_header',
        'passes/MethodSignatures.cpp': 'cpp_source',
        'passes/MethodSignatures.hpp': 'cpp_header',
        'passes/NominalSignatures.cpp': 'cpp_source',
        'passes/NominalSignatures.hpp': 'cpp_header',
        'passes/PackedFields.cpp': 'cpp_source',
        'passes/PackedFields.hpp': 'cpp_header',
        'passes/Prepare.cpp': 'cpp_source',
        'passes/Prepare.hpp': 'cpp_header',
        'passes/ResultBorrows.cpp': 'cpp_source',
        'passes/ResultBorrows.hpp': 'cpp_header',
        'passes/RuntimeSignatures.cpp': 'cpp_source',
        'passes/RuntimeSignatures.hpp': 'cpp_header',
        'passes/SignatureBounds.cpp': 'cpp_source',
        'passes/SignatureBounds.hpp': 'cpp_header',
        'passes/Signatures.cpp': 'cpp_source',
        'passes/Signatures.hpp': 'cpp_header',
        'passes/TemplateSignatures.cpp': 'cpp_source',
        'passes/TemplateSignatures.hpp': 'cpp_header',
        'passes/TraitValidation.cpp': 'cpp_source',
        'passes/TraitValidation.hpp': 'cpp_header',
        'passes/Units.cpp': 'cpp_source',
        'passes/Units.hpp': 'cpp_header',
        'surface/Dependencies.cpp': 'cpp_source',
        'surface/Dependencies.hpp': 'cpp_header',
        'surface/Describe.cpp': 'cpp_source',
        'surface/Describe.hpp': 'cpp_header',
        'surface/DescribeDecls.cpp': 'cpp_source',
        'surface/DescribeInternal.hpp': 'cpp_header',
        'surface/DescribeTypes.cpp': 'cpp_source',
        'surface/Hash.cpp': 'cpp_source',
        'types/Aliases.cpp': 'cpp_source',
        'types/Aliases.hpp': 'cpp_header',
        'types/ArrayStorage.cpp': 'cpp_source',
        'types/ArrayStorage.hpp': 'cpp_header',
        'types/CRepresentation.cpp': 'cpp_source',
        'types/CRepresentation.hpp': 'cpp_header',
        'types/Construction.hpp': 'cpp_header',
        'types/EnumBacking.cpp': 'cpp_source',
        'types/EnumBacking.hpp': 'cpp_header',
        'types/Facts.cpp': 'cpp_source',
        'types/Facts.hpp': 'cpp_header',
        'types/FrameLayout.cpp': 'cpp_source',
        'types/FrameLayout.hpp': 'cpp_header',
        'types/LanguageTypes.cpp': 'cpp_source',
        'types/LanguageTypes.hpp': 'cpp_header',
        'types/LayoutQueries.cpp': 'cpp_source',
        'types/LayoutQueries.hpp': 'cpp_header',
        'types/LengthFolding.cpp': 'cpp_source',
        'types/LengthFolding.hpp': 'cpp_header',
        'types/NominalLayout.cpp': 'cpp_source',
        'types/NominalLayout.hpp': 'cpp_header',
        'types/PromisePadding.cpp': 'cpp_source',
        'types/PromisePadding.hpp': 'cpp_header',
        'types/Resolve.cpp': 'cpp_source',
        'types/Resolve.hpp': 'cpp_header',
        'types/ResolveAlias.cpp': 'cpp_source',
        'types/ResolveAlias.hpp': 'cpp_header',
        'types/ResultPositions.cpp': 'cpp_source',
        'types/ResultPositions.hpp': 'cpp_header',
        'types/ResultShape.cpp': 'cpp_source',
        'types/Simd.cpp': 'cpp_source',
        'types/Simd.hpp': 'cpp_header',
        'types/TemplateResolution.cpp': 'cpp_source',
        'types/TemplateResolution.hpp': 'cpp_header',
        'types/TypeLimits.cpp': 'cpp_source',
        'types/TypeLimits.hpp': 'cpp_header',
        'types/VoidResult.cpp': 'cpp_source',
        'types/VoidResult.hpp': 'cpp_header',
    },
    'src/source': {
        'BodySkips.hpp': 'cpp_header',
        'ExportRoute.hpp': 'cpp_header',
        'FilesystemProbe.cpp': 'cpp_source',
        'FilesystemProbe.hpp': 'cpp_header',
        'InputProbe.hpp': 'cpp_header',
        'ModuleLookup.hpp': 'cpp_header',
        'PackagePlan.hpp': 'cpp_header',
        'PackageSpelling.cpp': 'cpp_source',
        'PackageSpelling.hpp': 'cpp_header',
        'ShippedStd.cpp': 'cpp_source',
        'ShippedStd.hpp': 'cpp_header',
        'SourceFile.cpp': 'cpp_source',
        'SourceFile.hpp': 'cpp_header',
        'SourceLimits.cpp': 'cpp_source',
        'SourceLimits.hpp': 'cpp_header',
        'SourceOrigin.hpp': 'cpp_header',
        'Span.hpp': 'cpp_header',
    },
    'src/support': {
        'Fingerprint.cpp': 'cpp_source',
        'Fingerprint.hpp': 'cpp_header',
        'GeneratedSourceTree.hpp': 'cpp_header',
        'StageTimer.hpp': 'cpp_header',
        'ToolName.hpp': 'cpp_header',
    },
    'src/support/count': {
        'ParseCount.cpp': 'cpp_source',
        'ParseCount.hpp': 'cpp_header',
    },
    'src/support/json_escape': {
        'JsonEscape.cpp': 'cpp_source',
        'JsonEscape.hpp': 'cpp_header',
    },
    'src/syntax': {
        'AnnotationParser.cpp': 'cpp_source',
        'Annotations.cpp': 'cpp_source',
        'Annotations.hpp': 'cpp_header',
        'CallableDeclarations.cpp': 'cpp_source',
        'Declarations.cpp': 'cpp_source',
        'Entry.cpp': 'cpp_source',
        'Entry.hpp': 'cpp_header',
        'Expressions.cpp': 'cpp_source',
        'Identifier.hpp': 'cpp_header',
        'Layout.hpp': 'cpp_header',
        'Lexer.cpp': 'cpp_source',
        'Lexer.hpp': 'cpp_header',
        'LexerInternal.hpp': 'cpp_header',
        'Literals.cpp': 'cpp_source',
        'Literals.hpp': 'cpp_header',
        'MatchPatterns.cpp': 'cpp_source',
        'Parser.cpp': 'cpp_source',
        'Parser.hpp': 'cpp_header',
        'ParserCursor.cpp': 'cpp_source',
        'ParserInternal.hpp': 'cpp_header',
        'PathSpans.cpp': 'cpp_source',
        'PathSpans.hpp': 'cpp_header',
        'PrimaryExpressions.cpp': 'cpp_source',
        'Selection.cpp': 'cpp_source',
        'Selection.hpp': 'cpp_header',
        'Statements.cpp': 'cpp_source',
        'Token.hpp': 'cpp_header',
        'Trivia.hpp': 'cpp_header',
        'TypeDeclarations.cpp': 'cpp_source',
        'Types.cpp': 'cpp_source',
    },
    'src/target': {
        'ObjectFormat.hpp': 'cpp_header',
        'TargetPlan.cpp': 'cpp_source',
        'TargetPlan.hpp': 'cpp_header',
        'TargetSdkManifest.cpp': 'cpp_source',
        'TargetSdkManifest.hpp': 'cpp_header',
        'arch_intrinsics.inc': 'inc_fragment',
        'arch_intrinsics_aarch64.inc': 'inc_fragment',
    },
    'src/toolchain': {
        'ArchivePreflight.cpp': 'cpp_source',
        'ArchivePreflight.hpp': 'cpp_header',
        'EnvironmentFilter.cpp': 'cpp_source',
        'EnvironmentFilter.hpp': 'cpp_header',
        'HostLayout.cpp': 'cpp_source',
        'HostLayout.hpp': 'cpp_header',
        'HostManifest.cpp': 'cpp_source',
        'HostManifest.hpp': 'cpp_header',
        'Resolver.cpp': 'cpp_source',
        'Resolver.hpp': 'cpp_header',
        'Trust.cpp': 'cpp_source',
        'Trust.hpp': 'cpp_header',
    },
    'src/transform': {
        'AsyncTransform.hpp': 'cpp_header',
    },
    'tests': {
        'AccessPolicyTests.cpp': 'cpp_test',
        'AnalysisCancelTests.cpp': 'cpp_test',
        'ArchTableTests.cpp': 'cpp_test',
        'ArenaInternerTests.cpp': 'cpp_test',
        'BuildDemandTests.cpp': 'cpp_test',
        'CAbiProbeTests.cpp': 'cpp_test',
        'CapabilityGraphTests.cpp': 'cpp_test',
        'CheckManifestTests.cpp': 'cpp_test',
        'DebugUnitTests.cpp': 'cpp_test',
        'DiagnosticIndexTests.cpp': 'cpp_test',
        'DocCommentTests.cpp': 'cpp_test',
        'DocMarkdownTests.cpp': 'cpp_test',
        'FnReusePlanTests.cpp': 'cpp_test',
        'FnSummaryTests.cpp': 'cpp_test',
        'HashTests.cpp': 'cpp_test',
        'IrFailureTests.cpp': 'cpp_test',
        'LayoutProbeTests.cpp': 'cpp_test',
        'LlvmSinkTests.cpp': 'cpp_test',
        'LlvmSmokeTests.cpp': 'cpp_test',
        'LspIntervalIndexTests.cpp': 'cpp_test',
        'LspReviewedEditTests.cpp': 'cpp_test',
        'ProcessCaptureTests.cpp': 'cpp_test',
        'RangeProofTests.cpp': 'cpp_test',
        'ResolutionSpansTests.cpp': 'cpp_test',
        'RuntimeEmbedTests.cpp': 'cpp_test',
        'TargetLifecycleTests.cpp': 'cpp_test',
        'TargetModelTests.cpp': 'cpp_test',
        'TargetPlanTests.cpp': 'cpp_test',
        'TestImpactTests.cpp': 'cpp_test',
        'ToolchainResolverTests.cpp': 'cpp_test',
        'ToolchainTrustTests.cpp': 'cpp_test',
        'Utf8ProbeTests.cpp': 'cpp_test',
        'Utf8Tests.cpp': 'cpp_test',
        'VendorLinkTests.cpp': 'cpp_test',
        'VeylSymbolsTests.cpp': 'cpp_test',
    },
    'tests/analysis': {
        'PassReportingTests.cpp': 'cpp_test',
    },
    'tests/backend': {
        'llvm/EmissionTests.cpp': 'cpp_test',
        'llvm/OwnershipTests.cpp': 'cpp_test',
        'llvm/SinkResourcesTests.cpp': 'cpp_test',
        'x64/BackendTests.cpp': 'cpp_test',
        'x64/ObjectFixturesTest.hpp': 'cpp_header',
        'x64/ObjectFixturesTests.cpp': 'cpp_test',
    },
    'tests/base': {
        'CancellationTests.cpp': 'cpp_test',
        'DepthLimitsTests.cpp': 'cpp_test',
        'DigestTests.cpp': 'cpp_test',
        'InternerTests.cpp': 'cpp_test',
        'StringHashTests.cpp': 'cpp_test',
        'concurrency/WorkerContractTests.cpp': 'cpp_test',
    },
    'tests/borrow': {
        'CheckBorrowsTests.cpp': 'cpp_test',
        'OptionsTests.cpp': 'cpp_test',
        'SparseTests.cpp': 'cpp_test',
    },
    'tests/cache': {
        'AstCodecTests.cpp': 'cpp_test',
        'PackageDagTests.cpp': 'cpp_test',
        'ParsedModuleEquivalence.hpp': 'cpp_header',
        'ParsedModuleEquivalenceTests.cpp': 'cpp_test',
        'ProgramTablesTests.cpp': 'cpp_test',
        'RecordWireTests.cpp': 'cpp_test',
        'SnapshotFormatTests.cpp': 'cpp_test',
        'StdlibEligibilityTests.cpp': 'cpp_test',
        'SummaryTests.cpp': 'cpp_test',
        'SyntaxCodecWireTests.cpp': 'cpp_test',
    },
    'tests/cli': {
        'CommandRouteTests.cpp': 'cpp_test',
    },
    'tests/concurrency': {
        'AdmissionBudgetTests.cpp': 'cpp_test',
    },
    'tests/daemon': {
        'DaemonBudgetTests.cpp': 'cpp_test',
        'WarmProgramTests.cpp': 'cpp_test',
    },
    'tests/diagnostics': {
        'DiagnosticTests.cpp': 'cpp_test',
        'SemanticOptionsTests.cpp': 'cpp_test',
    },
    'tests/driver': {
        'CguArtifactsTests.cpp': 'cpp_test',
        'LinkStagingTests.cpp': 'cpp_test',
        'RequestScopeTests.cpp': 'cpp_test',
        'SummaryRetryTests.cpp': 'cpp_test',
    },
    'tests/fuzz': {
        'FuzzConfigTests.cpp': 'cpp_test',
        'FuzzFrontendTests.cpp': 'cpp_test',
        'FuzzLspTests.cpp': 'cpp_test',
        'FuzzManifestTests.cpp': 'cpp_test',
        'FuzzSummaryTests.cpp': 'cpp_test',
        'FuzzSymbolizeTests.cpp': 'cpp_test',
        'FuzzUtf8Tests.cpp': 'cpp_test',
    },
    'tests/ir': {
        'ArrayPassingTests.cpp': 'cpp_test',
        'BuilderTests.cpp': 'cpp_test',
        'IdentityTests.cpp': 'cpp_test',
        'OperandTextTests.cpp': 'cpp_test',
        'RecordLayoutTests.cpp': 'cpp_test',
        'ReflectionTests.cpp': 'cpp_test',
    },
    'tests/link': {
        'LinkContractTests.cpp': 'cpp_test',
    },
    'tests/lowering': {
        'LoweringTests.cpp': 'cpp_test',
    },
    'tests/model': {
        'ModelLifetimeTests.cpp': 'cpp_test',
        'SurfaceHashTests.cpp': 'cpp_test',
    },
    'tests/modules': {
        'EmbeddedInputsTests.cpp': 'cpp_test',
        'ImportCandidatesTests.cpp': 'cpp_test',
        'LoadTests.cpp': 'cpp_test',
    },
    'tests/package': {
        'ResolutionTests.cpp': 'cpp_test',
    },
    'tests/partition': {
        'CrossUnitTests.cpp': 'cpp_test',
        'GenericsPartitionTests.cpp': 'cpp_test',
        'InstanceOriginsTests.cpp': 'cpp_test',
        'LoweringQueryTests.cpp': 'cpp_test',
        'MemoTemplateTests.cpp': 'cpp_test',
        'PanicGraphTests.cpp': 'cpp_test',
        'VerdictTests.cpp': 'cpp_test',
    },
    'tests/platform': {
        'CacheLocationTests.cpp': 'cpp_test',
        'FileStatTests.cpp': 'cpp_test',
        'FilesTests.cpp': 'cpp_test',
        'InputLimitsTests.cpp': 'cpp_test',
    },
    'tests/probes': {
        'BodyResultTests.cpp': 'cpp_test',
        'DeclOnlyStdTests.cpp': 'cpp_test',
        'LinkDemandsTests.cpp': 'cpp_test',
        'PinningTests.cpp': 'cpp_test',
        'PkgSnapshotTests.cpp': 'cpp_test',
    },
    'tests/sema': {
        'AnnotationDeclarationsTests.cpp': 'cpp_test',
        'AssociatedTypesTests.cpp': 'cpp_test',
        'BackedEnumRangesTests.cpp': 'cpp_test',
        'BodyPrefixTests.cpp': 'cpp_test',
        'BodyScheduleTests.cpp': 'cpp_test',
        'BoundDiagnosticsTests.cpp': 'cpp_test',
        'BoundsTests.cpp': 'cpp_test',
        'CAbiTests.cpp': 'cpp_test',
        'CheckedModule.hpp': 'cpp_header',
        'ClosureContextTests.cpp': 'cpp_test',
        'ClosureScopeTests.cpp': 'cpp_test',
        'ClosuresTests.cpp': 'cpp_test',
        'CompletionTests.cpp': 'cpp_test',
        'ConcreteCallsTests.cpp': 'cpp_test',
        'ConformanceDeclarationsTests.cpp': 'cpp_test',
        'ConformanceTests.cpp': 'cpp_test',
        'DeclarationIndexTests.cpp': 'cpp_test',
        'DeclarationRecoveryTests.cpp': 'cpp_test',
        'DeclarationsTests.cpp': 'cpp_test',
        'DefaultMethodsTests.cpp': 'cpp_test',
        'DeprecationTests.cpp': 'cpp_test',
        'DestructureTests.cpp': 'cpp_test',
        'EditorLinksTests.cpp': 'cpp_test',
        'EffectsTests.cpp': 'cpp_test',
        'ExhaustivenessTests.cpp': 'cpp_test',
        'FrameLayoutTests.cpp': 'cpp_test',
        'FunctionSignaturesTests.cpp': 'cpp_test',
        'GlobalSignaturesTests.cpp': 'cpp_test',
        'IncrementalTests.cpp': 'cpp_test',
        'InferenceTests.cpp': 'cpp_test',
        'InstanceTraitsTests.cpp': 'cpp_test',
        'InstantiateTests.cpp': 'cpp_test',
        'IntrinsicMethodsTests.cpp': 'cpp_test',
        'LayoutsTests.cpp': 'cpp_test',
        'LengthFoldingTests.cpp': 'cpp_test',
        'LookupDiagnosticsTests.cpp': 'cpp_test',
        'MatchIntervalsTests.cpp': 'cpp_test',
        'MaterializeTests.cpp': 'cpp_test',
        'NominalSignaturesTests.cpp': 'cpp_test',
        'NumericLiteralsTests.cpp': 'cpp_test',
        'PostSignaturePassesTests.cpp': 'cpp_test',
        'RegistrationTests.cpp': 'cpp_test',
        'ReplayTests.cpp': 'cpp_test',
        'RequirementsTests.cpp': 'cpp_test',
        'ResolveAliasTests.cpp': 'cpp_test',
        'ResolveTests.cpp': 'cpp_test',
        'ResultShapeTests.cpp': 'cpp_test',
        'SignaturesTests.cpp': 'cpp_test',
        'SurfaceTests.cpp': 'cpp_test',
        'SymbolsTests.cpp': 'cpp_test',
        'TypeFactsTests.cpp': 'cpp_test',
        'TypeParametersTests.cpp': 'cpp_test',
        'UnitsTests.cpp': 'cpp_test',
        'VisibilityTests.cpp': 'cpp_test',
        'WaveDiagnosticsTests.cpp': 'cpp_test',
        'WorkerContextTests.cpp': 'cpp_test',
        'WorkerOutcomeTests.cpp': 'cpp_test',
    },
    'tests/source': {
        'FilesystemProbeTests.cpp': 'cpp_test',
        'InputProbeTests.cpp': 'cpp_test',
        'SourceFileTests.cpp': 'cpp_test',
        'SpanTests.cpp': 'cpp_test',
    },
    'tests/support': {
        'CompilerTestSession.cpp': 'cpp_source',
        'CompilerTestSession.hpp': 'cpp_header',
        'CompilerTestSessionTests.cpp': 'cpp_test',
        'TestWorkerMain.cpp': 'cpp_source',
    },
    'tests/syntax': {
        'AnnotationsTests.cpp': 'cpp_test',
        'LexProbeTests.cpp': 'cpp_test',
        'ParserTests.cpp': 'cpp_test',
        'PathSpansTests.cpp': 'cpp_test',
        'TypeParserTests.cpp': 'cpp_test',
    },
}
NAMES = {
    "cpp_header": r"[A-Z][A-Za-z0-9]*\.hpp",
    "cpp_source": r"[A-Z][A-Za-z0-9]*\.cpp",
    "cpp_test": r"[A-Z][A-Za-z0-9]*Tests\.cpp",
    "c_header": r"[A-Z][A-Za-z0-9]*\.h",
    "c_source": r"[A-Z][A-Za-z0-9]*\.c",
    "inc_fragment": r"[A-Za-z][A-Za-z0-9_]*\.inc",
    "def_fragment": r"[A-Za-z][A-Za-z0-9_]*\.def",
}
FRAGMENT_ROLES = frozenset({"inc_fragment", "def_fragment"})
C_PROBE_FLAGS = ("-x", "c", "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic-errors", "-fsyntax-only")
CXX_PROBE_FLAGS = ("-x", "c++", "-std=c++23", "-fno-exceptions", "-fno-rtti", "-Wall", "-Wextra",
                   "-Wconversion", "-Wshadow", "-Wswitch-enum", "-Werror", "-fsyntax-only")
LEADING_COMMENTS = re.compile(r"^(?:[ \t\r\n]|//[^\n]*|/\*.*?\*/)*", re.S)
COMMENT_TOKEN = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)
C_LANG_HINT = re.compile(r"//[ \t]*clang-format[ \t]+Language:[ \t]*C[ \t]*")
FRAGMENT_GUARD = re.compile(
    r"#[ \t]*(?:ifndef[ \t]+(?P<ifndef>\w+)|if[ \t]+![ \t]*defined[ \t]*(?:\([ \t]*(?P<defp>\w+)[ \t]*\)|(?P<defb>\w+)))"
    r"[ \t]*\n[ \t]*#[ \t]*define[ \t]+(?P<macro>\w+)\b(?!\()"
)
POLICY = {
    ".clang-format": "60143400c78283613d9037587fb85c97d9298cd76d52c387cfde519d2f256e7f",
    ".clang-tidy": "030bc35a60e325e9bcd2ef60ab0b506d4ed4a4d744bf2571182287e834ef96e9",
    "STYLE_GUIDE.md": "945aa091f63a5ca93dc210ad8614cba42b5c698ed8b5ebecf51fec4e078e1275",
}
REQUIRED = {"-std=c++23", "-fno-exceptions", "-fno-rtti", "-Wall", "-Wextra", "-Wconversion",
            "-Wshadow", "-Wswitch-enum", "-Werror"}
RULES = {"readability-identifier-naming", "readability-inconsistent-declaration-parameter-name",
         "modernize-use-trailing-return-type", "bugprone-unsafe-functions",
         "bugprone-unused-return-value", "bugprone-unchecked-optional-access",
         "bugprone-signed-bitwise", "readability-braces-around-statements",
         "google-explicit-constructor", "modernize-avoid-c-style-cast",
         "bugprone-assert-side-effect"}


CPP_SUFFIXES = {".h", ".hpp", ".hh", ".hxx", ".c", ".cc", ".cpp", ".cxx", ".inc", ".def"}
NON_HOST_SUBDIRS = {
    "tests": ("abi_probes", "host", "bind_c", "ergonomics", "std_os", "vendor"),
    "tests/fuzz": ("bind_c",),
}
PLATFORM_ONLY_SOURCES = {
    "src/WindowsSdk.cpp": "nt",
}


def inventory(folder, roles, submodules=()):
    sub_prefixes = tuple(sub.rstrip("/") + "/" for sub in submodules)
    names = {
        p.relative_to(folder).as_posix()
        for p in folder.rglob("*")
        if p.is_file() and p.suffix in CPP_SUFFIXES
        and not p.relative_to(folder).as_posix().startswith(sub_prefixes)
    }
    if not names or names != roles.keys():
        raise RuntimeError(f"missing or unclassified host inputs: {sorted(names ^ roles.keys())}")
    if len(set(map(str.casefold, names))) != len(names):
        raise RuntimeError("case-insensitive collision in host inventory")
    for name, role in roles.items():
        if role not in NAMES or not re.fullmatch(NAMES[role], Path(name).name):
            raise RuntimeError(f"{name}: invalid {role} filename")
    return sorted(folder / name for name in names)


def validate_flags(args):
    missing = REQUIRED - set(args)
    if missing:
        raise RuntimeError(f"missing required host flags: {sorted(missing)}")
    for arg in args:
        if (arg in {"-w", "-fexceptions", "-frtti", "-fcxx-exceptions"}
                or arg.startswith(("-Wno-", "-include", "/FI", "-FI"))
                or (arg.startswith("-std=") and arg != "-std=c++23")):
            raise RuntimeError(f"conflicting host flag: {arg}")


def tools(cache):
    version = cache["AGNI_LLVM_VERSION"]
    if os.name == "nt":
        os.environ["INCLUDE"] = cache["AGNI_HOST_INCLUDE"]
        os.environ["LIB"] = cache["AGNI_HOST_LIB"]
    compiler = Path(cache["CMAKE_CXX_COMPILER"])
    c_compiler = Path(cache["AGNI_CLANG"])
    directory = c_compiler.parent
    if not compiler.is_absolute() or not c_compiler.is_absolute() or not directory.is_absolute():
        raise RuntimeError("configured compiler and Clang paths must be absolute")
    paths = {"compiler": compiler, "c_compiler": c_compiler}
    for tool in ("clang-format", "clang-tidy"):
        suffixes = (".exe",) if os.name == "nt" else ("-" + version.split(".")[0], "")
        path = next((directory / (tool + end) for end in suffixes if (directory / (tool + end)).is_file()), None)
        if path is None:
            raise RuntimeError(f"missing {tool} beside configured Clang in {directory}")
        paths[tool] = path
    for path in paths.values():
        require_version(run([path, "--version"]).decode(), version)
    return paths


def format_twice(tool, name, source):
    command = [tool, "--style=file", "--fallback-style=none", f"--assume-filename={name}"]
    formatted = run(command, data=source)
    if run(command, data=formatted) != formatted:
        raise RuntimeError(f"{name}: formatting is not stable")
    return formatted


def commands_for(path, commands):
    rows = [row for row in commands if Path(row["directory"], row["file"]).resolve() == path]
    if not rows:
        raise RuntimeError(f"missing host command: {path}")
    return rows


def check_pragma(source):
    text = cpp_source.without_comments(source).strip()
    once = r"(?m)^[ \t]*#[ \t]*pragma[ \t]+once[ \t]*$"
    if not re.match(once, text) or len(re.findall(once, text)) != 1:
        raise RuntimeError("expected one leading #pragma once")
    first = text.split("\n", 1)[-1].lstrip()
    if re.match(r"#\s*ifndef\s+(\w+)\s*\n\s*#\s*define\s+\1\b", first):
        raise RuntimeError("duplicate header protection")


def check_c_pragma(source):
    prefix = LEADING_COMMENTS.match(source)[0]
    comments = COMMENT_TOKEN.findall(prefix)
    if not any(C_LANG_HINT.fullmatch(comment.rstrip("\r")) for comment in comments):
        raise RuntimeError("expected leading // clang-format Language: C hint")
    check_pragma(source)


def check_fragment(source):
    text = cpp_source.without_comments(source)
    if re.search(r"(?m)^[ \t]*#[ \t]*pragma[ \t]+once\b", text):
        raise RuntimeError("repeat-inclusion fragment must not use #pragma once")
    stripped = text.lstrip()
    match = FRAGMENT_GUARD.match(stripped)
    if match:
        guard = match["ifndef"] or match["defp"] or match["defb"]
        if match["macro"] == guard:
            depth = 0
            lines = stripped.splitlines()
            for index, line in enumerate(lines):
                directive = re.match(r"[ \t]*#[ \t]*(if|ifdef|ifndef|endif)\b", line)
                if directive:
                    if directive[1] == "endif":
                        depth -= 1
                        if depth == 0:
                            if all(not tail.strip() for tail in lines[index + 1:]):
                                raise RuntimeError("repeat-inclusion fragment must not use an include guard")
                            break
                    else:
                        depth += 1


def _strip_lang_flag(flags):
    result = []
    items = iter(flags)
    for flag in items:
        if flag == "-x":
            next(items, None)
        elif not flag.startswith("-x"):
            result.append(flag)
    return result


def _c_probe_extra_flags(flags):
    excluded = {"-fexceptions", "-frtti", "-fcxx-exceptions", "-fno-exceptions", "-fno-rtti", "-nostdinc++"}
    result = []
    items = iter(_strip_lang_flag(flags))
    for flag in items:
        if flag in excluded or flag.startswith(("-std=", "-stdlib=", "-W", "-pedantic")):
            continue
        result.append(flag)
    return result


def check_c_header(programs, path, rows=None):
    check_c_pragma(path.read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory(prefix="agni-c-header-") as temporary:
        probe = Path(temporary) / "HeaderProbe.c"
        probe.write_text(f'#include "{path.as_posix()}"\n' * 2, encoding="utf-8")
        if not rows:
            run([programs["c_compiler"], *C_PROBE_FLAGS, probe])
            run([programs["compiler"], *CXX_PROBE_FLAGS, probe])
            return
        for row in rows:
            flags = header_flags(path, row)
            c_flags = _c_probe_extra_flags(flags)
            cxx_flags = _strip_lang_flag(flags)
            run([programs["c_compiler"], *c_flags, *C_PROBE_FLAGS, probe], cwd=row["directory"])
            run([programs["compiler"], *cxx_flags, *CXX_PROBE_FLAGS, probe], cwd=row["directory"])


def check_header(programs, path, rows, *, extra_flags=()):
    check_pragma(path.read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory(prefix="agni-header-") as temporary:
        probe = Path(temporary) / "Include.cpp"
        probe.write_text(f'#include "{path.as_posix()}"\n' * 2, encoding="utf-8")
        for row in rows:
            flags = header_flags(path, row)
            run([programs["compiler"], *flags, *extra_flags, "-fsyntax-only", probe], cwd=row["directory"])


def tidy_header_only(tidy, path, rows, *, extra_flags=()):
    with tempfile.TemporaryDirectory(prefix="agni-header-tidy-") as temporary:
        probe = Path(temporary) / "HeaderTidy.cpp"
        probe.write_text(f'#include "{path.as_posix()}"\n', encoding="utf-8")
        for row in rows:
            flags = header_flags(path, row)
            run([*tidy, f"--header-filter={re.escape(path.name)}$", probe, "--", *flags, *extra_flags],
                cwd=row["directory"])


def _file_sha256(path, memo):
    resolved = path.resolve()
    digest = memo.get(resolved)
    if digest is None:
        digest = hashlib.sha256(resolved.read_bytes()).hexdigest()
        memo[resolved] = digest
    return digest


def _transitive_deps(start, root, build, config, multi):
    """Return sorted resolved paths for start and all transitive local includes, or None if unresolvable."""
    pending = [start.resolve()]
    visited = set()
    generated_dirs = [build / "generated"]
    if multi and config:
        generated_dirs.insert(0, build / "generated" / config)
        generated_dirs.append(build / "generated" / "formatter" / config)
    else:
        generated_dirs.append(build / "generated" / "formatter")
    while pending:
        path = pending.pop()
        if path in visited:
            continue
        visited.add(path)
        text = path.read_text(encoding="utf-8-sig").replace("\\\n", "")
        if re.search(r"\*/[ \t]*#[ \t]*include|^[ \t]*#[ \t]*/\*", text, re.M):
            return None
        for quoted, angled in check_cpp.INCLUDE.findall(text):
            name = quoted or angled
            if not name:
                return None
            roots = [root / "src", root / "include", *generated_dirs]
            if quoted:
                roots.insert(0, path.parent)
            for directory in roots:
                candidate = Path(os.path.abspath(directory / name))
                if candidate.is_file():
                    if candidate.is_relative_to(root) or candidate.is_relative_to(build):
                        pending.append(candidate.resolve())
                    break
    return sorted(visited)


def _header_only_rows(path, commands_by_file, consumers_by_header, owned_units):
    """Find compile commands to validate a header-only .hpp file."""
    owned_rows = []
    other_rows = []
    seen = set()
    candidates = []
    if path.is_relative_to(ROOT / "src"):
        rel = path.relative_to(ROOT / "src")
        test_path = (ROOT / "tests" / rel.with_name(path.stem + "Tests.cpp")).resolve()
        if test_path.is_file():
            candidates.append(test_path)
    pending = [path.resolve()]
    visited_headers = set()
    while pending:
        current = pending.pop()
        if current in visited_headers:
            continue
        visited_headers.add(current)
        for consumer in sorted(consumers_by_header.get(current, ())):
            resolved_consumer = consumer.resolve()
            if resolved_consumer in commands_by_file:
                candidates.append(resolved_consumer)
            else:
                pending.append(resolved_consumer)
    for candidate in candidates:
        for row in commands_by_file.get(candidate, ()):
            flags_key = (row["directory"], tuple(header_flags(path, row)))
            if flags_key not in seen:
                seen.add(flags_key)
                if candidate in owned_units:
                    owned_rows.append(row)
                else:
                    other_rows.append(row)
    if owned_rows:
        return owned_rows, True
    if other_rows:
        return other_rows[:1], False
    raise RuntimeError(f"missing compiled consumer for header-only file: {path}")


def check(build, config, report, *, jobs=None, use_cache=True, shard=None, changed_since=None):
    check_no_nested_configs(ROOT)
    files = inventory(HOST_TESTS, FILES)
    role_map = {HOST_TESTS / name: role for name, role in FILES.items()}
    module_keys = sorted(MODULES.keys())
    for folder, roles in MODULES.items():
        directory = ROOT / folder
        submodules = [
            other[len(folder) + 1:]
            for other in module_keys
            if other != folder and other.startswith(folder + "/")
        ] + list(NON_HOST_SUBDIRS.get(folder, ()))
        files.extend(inventory(directory, roles, submodules=submodules))
        for name, role in roles.items():
            role_map[directory / name] = role
    for name, digest in POLICY.items():
        if hashlib.sha256((STANDARD / name).read_bytes()).hexdigest() != digest:
            raise RuntimeError(f"{name}: changed frozen host standard")
    cache = check_cpp.cmake_cache(build)
    multi = bool(cache.get("CMAKE_CONFIGURATION_TYPES"))
    if not multi and config != cache["CMAKE_BUILD_TYPE"]:
        raise RuntimeError(f"wrong host configuration: {config}")
    programs = tools(cache)
    tidy = [programs["clang-tidy"], f"--config-file={STANDARD / '.clang-tidy'}"]
    run([*tidy, "--verify-config"])
    enabled = set(run([*tidy, "--list-checks"]).decode().splitlines()[1:])
    enabled = {key.strip() for key in enabled if key.strip()}
    if RULES - enabled:
        raise RuntimeError(f"missing host diagnostics: {sorted(RULES - enabled)}")
    report.update(version=cache["AGNI_LLVM_VERSION"], tools={k: str(p) for k, p in programs.items()},
                  config=config, checks=sorted(enabled), units=[])
    cache_path = build / f"host-standard-cache-{config}.json"
    stamp_in = {}
    if use_cache and cache_path.is_file():
        try:
            loaded = json.loads(cache_path.read_text(encoding="utf-8"))
            if isinstance(loaded, dict):
                stamp_in = loaded
        except (OSError, ValueError):
            stamp_in = {}
    policy_fp = "|".join(
        f"{k}={hashlib.sha256((STANDARD / k).read_bytes()).hexdigest()}"
        for k in sorted(POLICY)
    ) + f"|ver={cache['AGNI_LLVM_VERSION']}"
    sha_memo = {}
    worker_count = jobs or check_cpp.default_tidy_jobs()
    with check_cpp.compile_database(build, cache, config) as (database, commands):
        commands_by_file = {}
        for row in commands:
            resolved = Path(row["directory"], row["file"]).resolve()
            commands_by_file.setdefault(resolved, []).append(row)
        all_sources = sorted(
            fp for fp in commands_by_file
            if fp.is_file() and (fp.is_relative_to(ROOT / "src") or fp.is_relative_to(ROOT / "tests"))
        )
        owned_units = {
            p.resolve() for p in files if role_map[p] in {"cpp_source", "cpp_test"}
        }
        needs_header_consumers = any(
            role_map[p] == "cpp_header" and not p.with_suffix(".cpp").is_file() for p in files
        )
        consumers_by_header = (
            check_cpp.include_graph(all_sources, ROOT) or {}
            if needs_header_consumers else {}
        )

        # Phase 1: fast synchronous validation (inventory, flags, matching-header-first)
        tasks = []
        for path in files:
            role = role_map[path]
            rel = path.relative_to(ROOT).as_posix()
            if role in FRAGMENT_ROLES:
                check_fragment(path.read_text(encoding="utf-8"))
                tasks.append((path, role, rel, [], False, None))
                continue
            if role == "c_header":
                unit = next((p for p in (path.with_suffix(".c"), path.with_suffix(".cpp")) if p.is_file()), None)
                rows = commands_by_file.get(unit.resolve(), []) if unit is not None else []
                if unit is not None and not rows:
                    raise RuntimeError(f"missing host command: {unit}")
                tasks.append((path, role, rel, rows, False, None))
                continue
            if role == "cpp_header":
                sibling = path.with_suffix(".cpp")
                if sibling.is_file():
                    rows = commands_by_file.get(sibling.resolve(), [])
                    if not rows:
                        raise RuntimeError(f"missing host command: {sibling}")
                    for row in rows:
                        args = arguments(row)
                        if Path(args[0]).resolve() != programs["compiler"].resolve():
                            raise RuntimeError(f"{path}: host compiler mismatch")
                        validate_flags(args)
                    first = cpp_source.without_comments(sibling.read_text(encoding="utf-8")).lstrip()
                    expected_includes = (
                        (f'#include "{path.relative_to(ROOT / "src").as_posix()}"',)
                        if path.is_relative_to(ROOT / "src")
                        else (f'#include "{path.relative_to(ROOT / "tests").as_posix()}"', f'#include "{path.name}"')
                    )
                    if not first.startswith(expected_includes):
                        raise RuntimeError(f"{sibling}: expected the matching header first")
                    tasks.append((path, role, rel, rows, True, None))
                else:
                    rows, has_owned_consumer = _header_only_rows(path, commands_by_file, consumers_by_header, owned_units)
                    for row in rows:
                        args = arguments(row)
                        if Path(args[0]).resolve() != programs["compiler"].resolve():
                            raise RuntimeError(f"{path}: host compiler mismatch")
                        if has_owned_consumer:
                            validate_flags(args)
                    tasks.append((path, "cpp_header_only", rel, rows, has_owned_consumer, None))
                continue
            rows = commands_by_file.get(path.resolve(), [])
            if not rows:
                required_os = PLATFORM_ONLY_SOURCES.get(rel)
                if required_os and os.name != required_os:
                    tasks.append((path, "cpp_source_platform_other", rel, [], False, None))
                    continue
                raise RuntimeError(f"missing host command: {path}")
            for row in rows:
                args = arguments(row)
                if Path(args[0]).resolve() != programs["compiler"].resolve():
                    raise RuntimeError(f"{path}: host compiler mismatch")
                validate_flags(args)
            tasks.append((path, role, rel, rows, False, None))

        # Compute sound transitive content hashes
        work_items = []
        for path, role, rel, rows, has_owned_consumer, _ in tasks:
            if role in FRAGMENT_ROLES:
                work_items.append((path, role, rel, rows, has_owned_consumer, None))
                continue
            deps = _transitive_deps(path, ROOT, build, config, multi)
            if deps is None:
                key = None
            else:
                hasher = hashlib.sha256()
                hasher.update(policy_fp.encode("utf-8"))
                hasher.update(role.encode("utf-8"))
                hasher.update(str(has_owned_consumer).encode("utf-8"))
                for row in rows:
                    hasher.update(row["directory"].encode("utf-8"))
                    for arg in arguments(row):
                        hasher.update(arg.encode("utf-8"))
                        hasher.update(b"\0")
                for dep in deps:
                    hasher.update(str(dep).encode("utf-8"))
                    hasher.update(_file_sha256(dep, sha_memo).encode("utf-8"))
                key = hasher.hexdigest()
            work_items.append((path, role, rel, rows, has_owned_consumer, key))

        def run_item(item):
            path, role, rel, rows, has_owned_consumer, key = item
            if role in FRAGMENT_ROLES:
                return rel, len(rows), key, False
            if use_cache and key is not None and stamp_in.get(rel) == key:
                return rel, len(rows), key, True
            source = path.read_bytes()
            for token in cpp_source.LEXEME.finditer(source.decode("utf-8")):
                if re.match(r"/[/*]\s*clang-format\s+off\b", token[0]):
                    raise RuntimeError(f"{path}: disabled host formatting")
            if format_twice(programs["clang-format"], path, source) != source:
                raise RuntimeError(f"{path}: expected the Agni 1.1 layout")
            if role == "c_header":
                check_c_header(programs, path, rows)
            elif role == "cpp_header":
                check_header(programs, path, rows)
            elif role == "cpp_header_only":
                extra = () if has_owned_consumer else ("-std=c++23", "-fno-exceptions", "-fno-rtti", "-Wswitch-enum", "-Werror")
                check_header(programs, path, rows, extra_flags=extra)
                if not has_owned_consumer:
                    tidy_header_only(tidy, path, rows, extra_flags=extra)
            elif role == "cpp_source_platform_other":
                return rel, 0, key, False
            else:
                run([*tidy, "-p", database, path])
            return rel, len(rows), key, False

        # Optional diff-scoping and deterministic LPT sharding for CI parallelism.
        # Phase 1 synchronous validation (inventory, policy hashes, matching-header-first,
        # flag validation) always runs across 100% of host files above.
        selected_items = work_items
        if changed_since is not None:
            changed = check_cpp.changed_paths(changed_since, ROOT)
            if "scripts/check_host_standard.py" not in changed:
                non_frag = [item[0] for item in selected_items if item[1] not in FRAGMENT_ROLES]
                scoped = set(check_cpp.changed_scope(non_frag, changed_since, ROOT, build))
                selected_items = [
                    item for item in selected_items
                    if item[1] in FRAGMENT_ROLES or item[0] in scoped
                ]
        if shard is not None:
            shard_idx, shard_total = check_cpp.parse_shard(shard)
            non_frag = [item[0] for item in selected_items if item[1] not in FRAGMENT_ROLES]
            picked = set(check_cpp.shard_sources(non_frag, shard_idx, shard_total))
            selected_items = [
                item for item in selected_items
                if (item[1] in FRAGMENT_ROLES and shard_idx == 0) or item[0] in picked
            ]
            report["shard"] = {"index": shard_idx, "total": shard_total}

        # Schedule largest translation units first for best parallel load balance.
        ordered = sorted(selected_items, key=lambda item: -item[0].stat().st_size)
        results = {}
        errors = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, worker_count)) as pool:
            future_map = {pool.submit(run_item, item): item[2] for item in ordered}
            for future in concurrent.futures.as_completed(future_map):
                rel = future_map[future]
                try:
                    results[rel] = future.result()
                except Exception as exc:  # noqa: BLE001
                    errors.append(f"{rel}: {exc}")
        stamp_out = dict(stamp_in) if (shard is not None or changed_since is not None) else {}
        cached_count = 0
        for path, _, rel, _, _, _ in tasks:
            if rel not in results:
                continue
            _, cmd_count, key, was_cached = results[rel]
            report["units"].append({"file": rel, "commands": cmd_count})
            if key is not None:
                stamp_out[rel] = key
            if was_cached:
                cached_count += 1
        if use_cache:
            cache_path.write_text(json.dumps(stamp_out, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        if errors:
            raise RuntimeError("\n".join(sorted(errors)))
    checked_total = len(ordered)
    print(f"Agni 1.1 host profile: {checked_total}/{len(files)} files ({checked_total - cached_count} checked, "
          f"{cached_count} cached), {len(enabled)} checks")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--config", required=True)
    parser.add_argument("--report", required=True, type=Path)
    parser.add_argument("--jobs", type=int, default=None)
    parser.add_argument("--no-cache", action="store_true")
    parser.add_argument("--shard", default=None, help="Run LPT shard INDEX/TOTAL over host files.")
    parser.add_argument("--changed-since", default=None, help="Check only host files affected since git REF.")
    args = parser.parse_args()
    if args.shard is not None:
        try:
            check_cpp.parse_shard(args.shard)
        except ValueError as exc:
            parser.error(str(exc))
    report = {"passed": False}
    try:
        check(
            args.build_dir.resolve(),
            args.config,
            report,
            jobs=args.jobs,
            use_cache=not args.no_cache,
            shard=args.shard,
            changed_since=args.changed_since,
        )
        report["passed"] = True
    finally:
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
