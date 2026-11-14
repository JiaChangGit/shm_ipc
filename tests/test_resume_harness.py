"""續跑只沿用完整且等價的證據；失敗與來源漂移不能變成 cache hit。"""
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'scripts'))
import test_all as harness


class ResumeTests(unittest.TestCase):
    def setUp(self):
        self.temporary=tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root=Path(self.temporary.name)
        self.source=self.root/'prior'
        self.case_dir=self.source/'c'/'T001'
        self.case_dir.mkdir(parents=True)
        original=(ROOT/'scripts/test_all.py').read_bytes()
        self.original=self.root/'original.py'
        self.original.write_bytes(original)
        self.hashes=self.root/'hashes.json'
        data={'scripts/test_all.py':hashlib.sha256(original).hexdigest()}
        for name in ['c/src/queue.c','scripts/ipc_test_support.py','tests/scenarios.json']:
            p=self.root/name
            p.parent.mkdir(parents=True,exist_ok=True)
            p.write_text('unchanged')
            data[name]=hashlib.sha256(p.read_bytes()).hexdigest()
        self.hashes.write_text(json.dumps(data))
        self.case={'id':'T001','scenario':'T001','arguments':['--messages','1'],
                   'expected':'clean','messages':1,'checks':[]}
        self.catalog={'defaults':[],'cases':[self.case]}
        binary=self.root/'build/c/release/ipc-c'
        self.record={'command':[str(binary),'run','--messages','1','--out-dir',str(self.case_dir)]}
        (self.case_dir/'stdout.bin').write_text('RESULT status=OK\n')
        (self.case_dir/'stderr.bin').write_text('')
        self.result={'id':'T001','scenario':'T001','status':'PASS','errors':[], 'record':self.record}
        self.save()
        self.addCleanup(patch.stopall)
        patch.object(harness,'ROOT',self.root).start()
        patch.object(harness,'check_expectations',return_value=[]).start()

    def save(self):
        (self.case_dir/'case.json').write_text(json.dumps(self.result))
        (self.case_dir/'result.json').write_text(json.dumps(self.record))

    def load(self):
        return harness.load_resume_context(self.source,self.hashes,self.original,
                                           self.catalog,'c','release')

    def test_complete_pass_is_reused_and_missing_case_is_not(self):
        self.assertEqual(set(self.load()['reusable']),{'T001'})
        (self.case_dir/'case.json').unlink()
        self.assertEqual(self.load()['reusable'],{})

    def test_recorded_failure_is_not_retried(self):
        for status,errors in [('FAIL',[]),('PASS',['inconsistent error'])]:
            with self.subTest(status=status):
                self.result.update(status=status,errors=errors)
                self.save()
                with self.assertRaisesRegex(ValueError,'failed case'):
                    self.load()

    def test_changed_source_configuration_or_common_checker_is_rejected(self):
        for name in ['c/src/queue.c','scripts/ipc_test_support.py','tests/scenarios.json']:
            with self.subTest(name=name):
                p=self.root/name
                p.write_text('changed')
                with self.assertRaisesRegex(ValueError,'source changed'):
                    self.load()
                p.write_text('unchanged')

    def test_original_validator_must_match_fingerprint(self):
        self.original.write_text(self.original.read_text()+'\n# changed\n')
        with self.assertRaisesRegex(ValueError,'fingerprint'):
            self.load()

    def test_original_decision_function_changes_are_rejected_even_with_new_hash(self):
        text=self.original.read_text().replace('def validate_soak(record):','def validate_soak_changed(record):')
        self.original.write_text(text)
        d=json.loads(self.hashes.read_text())
        d['scripts/test_all.py']=hashlib.sha256(self.original.read_bytes()).hexdigest()
        self.hashes.write_text(json.dumps(d))
        with self.assertRaisesRegex(ValueError,'function changed'):
            self.load()

    def test_changed_arguments_are_not_reused(self):
        self.record['command'][3]='2'
        self.save()
        with self.assertRaisesRegex(ValueError,'command changed'):
            self.load()

    def test_raw_result_must_match_the_case_record(self):
        (self.case_dir/'result.json').write_text('{}')
        with self.assertRaisesRegex(ValueError,'raw result differs'):
            self.load()

    def test_missing_capture_is_rejected(self):
        (self.case_dir/'stderr.bin').unlink()
        with self.assertRaisesRegex(ValueError,'artifact missing'):
            self.load()

    def test_current_checks_must_pass_before_reuse(self):
        harness.check_expectations.return_value=['wrong count']
        with self.assertRaisesRegex(ValueError,'failed validation'):
            self.load()

    def test_catalog_identity_must_match(self):
        self.case['scenario']='different'
        with self.assertRaisesRegex(ValueError,'catalog'):
            self.load()


if __name__=='__main__':
    unittest.main()
