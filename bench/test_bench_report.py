"""Tests of bench/bench_report.py (merge and report; `run` needs svkt_bench and an idle machine).

  python -m unittest discover -s bench -p "test_bench_report.py"     (also a ctest entry: bench_report_tests)

Pure standard library. The committed result files and the tables of docs/PERFORMANCE.md are the main fixture: the
tables must be what `report` renders from those files (they are generated, never edited by hand).
"""
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
SCRIPT = os.path.join(HERE, "bench_report.py")
RESULTS = os.path.join(HERE, "results")
PERFORMANCE = os.path.join(REPO, "docs", "PERFORMANCE.md")
MARKER = "<!-- tables:"


def run_script(*args):
    """(exit code, stdout, stderr) of bench_report.py with these arguments."""
    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    done = subprocess.run([sys.executable, SCRIPT] + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          env=env)
    return done.returncode, done.stdout.decode("utf-8"), done.stderr.decode("utf-8")


def read_text(path):
    with open(path, encoding="utf-8") as f:  # universal newlines: the checkout may be CRLF
        return f.read()


class BenchReportTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="svkt_bench_report_")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def report(self, *files):
        out = os.path.join(self.tmp, "tables.md")
        code, _, err = run_script("report", *files, "-o", out)
        self.assertEqual(code, 0, err)
        return read_text(out)

    def test_the_tables_of_performance_md_are_what_report_renders_from_the_result_files(self):
        doc = read_text(PERFORMANCE)
        at = doc.find(MARKER)
        self.assertGreaterEqual(at, 0, "docs/PERFORMANCE.md has no tables marker")
        end = doc.find("\n", at)
        tables = self.report(os.path.join(RESULTS, "*.json"))
        self.assertEqual(doc[end:], "\n\n" + tables,
                         "docs/PERFORMANCE.md differs from the result files: regenerate it with "
                         "python bench/bench_report.py report \"bench/results/*.json\" --into docs/PERFORMANCE.md")

    def test_into_keeps_the_hand_written_part_and_replaces_the_tables(self):
        target = os.path.join(self.tmp, "doc.md")
        head = "# Numbers\n\nWritten by hand.\n\n" + MARKER + " generated -->"
        with open(target, "w", encoding="utf-8", newline="\n") as f:
            f.write(head + "\n\nold tables\n")
        files = os.path.join(RESULTS, "home-windows.json")
        code, _, err = run_script("report", files, "--into", target)
        self.assertEqual(code, 0, err)
        self.assertEqual(read_text(target), head + "\n\n" + self.report(files))
        # Without the marker line nothing is written.
        plain = os.path.join(self.tmp, "plain.md")
        with open(plain, "w", encoding="utf-8", newline="\n") as f:
            f.write("no marker\n")
        code, _, err = run_script("report", files, "--into", plain)
        self.assertEqual(code, 1)
        self.assertIn("no line starting with", err)
        self.assertEqual(read_text(plain), "no marker\n")

    def test_merge_of_single_documents_and_their_report(self):
        with open(os.path.join(RESULTS, "home-windows.json"), encoding="utf-8") as f:
            runs = json.load(f)["runs"][:3]
        for i, run in enumerate(runs):  # what `svkt_bench --json rN.json` writes on a machine without Python
            with open(os.path.join(self.tmp, "r%d.json" % i), "w", encoding="utf-8") as f:
                json.dump(run, f)
        out = os.path.join(self.tmp, "out")
        code, stdout, err = run_script("merge", os.path.join(self.tmp, "r*.json"), "--label", "box-1", "--out", out,
                                       "--note", "a test machine")
        self.assertEqual(code, 0, err)
        self.assertIn("(3 runs)", stdout)
        with open(os.path.join(out, "box-1.json"), encoding="utf-8") as f:
            merged = json.load(f)
        self.assertEqual(merged["schema"], 1)
        self.assertEqual(merged["label"], "box-1")
        self.assertEqual(merged["note"], "a test machine")
        self.assertEqual([r["label"] for r in merged["runs"]], ["box-1"] * 3)
        tables = self.report(os.path.join(out, "box-1.json"))
        self.assertIn("| box-1 |", tables)
        self.assertIn("a test machine", tables)
        zone = [r["single_thread"]["ns"]["static_zone"] for r in runs]
        cost_row = [line for line in tables.splitlines() if line.startswith("| box-1 |") and " - " in line]
        self.assertEqual(len(cost_row), 1, tables)
        cells = [c.strip() for c in cost_row[0].strip("|").split("|")]
        self.assertEqual(cells[2], "%.1f" % statistics.median(zone))  # machine, timestamp, zone, ...
        self.assertEqual(cells[-1], "%.1f - %.1f" % (min(zone), max(zone)))

    def test_merge_refuses_a_label_that_is_not_a_plain_file_name(self):
        for label in ("a/b", "..\\x", "has space", ""):
            code, _, err = run_script("merge", os.path.join(RESULTS, "home-windows.json"), "--label", label, "--out",
                                      self.tmp)
            self.assertEqual(code, 1, label)
            self.assertIn("--label", err)
        self.assertEqual(os.listdir(self.tmp), [])

    def test_report_refuses_another_schema_and_missing_files(self):
        other = os.path.join(self.tmp, "future.json")
        with open(other, "w", encoding="utf-8") as f:
            json.dump({"schema": 2, "label": "x", "runs": []}, f)
        code, _, err = run_script("report", other)
        self.assertEqual(code, 1)
        self.assertIn("schema 2", err)
        code, _, err = run_script("report", os.path.join(self.tmp, "none-*.json"))
        self.assertEqual(code, 1)


if __name__ == "__main__":
    unittest.main()
