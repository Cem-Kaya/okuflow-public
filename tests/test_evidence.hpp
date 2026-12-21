#pragma once
// Evidence that native tests and diagnostics keep (logs, mismatch images,
// recordings) lives in the checkout's ignored .build/test-evidence folder.
// run_test_gate.ps1 passes its resolved root through OKUFLOW_TEST_EVIDENCE_ROOT;
// direct CTest runs use the folder tests/CMakeLists.txt compiles in.

#include <QDir>
#include <QString>
#include <QtGlobal>

#ifndef OKUFLOW_TEST_EVIDENCE_DEFAULT
#error "tests/CMakeLists.txt defines OKUFLOW_TEST_EVIDENCE_DEFAULT for every test target."
#endif

namespace okuflow::test {

inline QString TestEvidenceRoot()
{
    const QString overridden = qEnvironmentVariable("OKUFLOW_TEST_EVIDENCE_ROOT").trimmed();
    if (!overridden.isEmpty() && QDir::isAbsolutePath(overridden)) return QDir::cleanPath(overridden);
    return QDir::cleanPath(QString::fromUtf8(OKUFLOW_TEST_EVIDENCE_DEFAULT));
}

inline QString TestEvidencePath(const QString& relative)
{
    return QDir(TestEvidenceRoot()).filePath(relative);
}

} // namespace okuflow::test
