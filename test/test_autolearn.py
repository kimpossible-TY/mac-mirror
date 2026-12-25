"""Check the on-device scheduling policy without torch, personal files or a live Mac."""
import importlib.util
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch


@unittest.skipUnless(sys.platform == 'darwin', 'macOS login agent')
class SchedulerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        script = Path(__file__).resolve().parents[1]/'tools/learning/autolearn.py'
        spec = importlib.util.spec_from_file_location('scheduler', script)
        cls.agent = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.agent)

    def test_thresholds(self):
        now = 100*self.agent.DAY
        choose = self.agent.reason
        self.assertIsNone(choose({},199,199,now))
        self.assertEqual(choose({},200,200,now),'initial')
        state = {'trained':now}
        self.assertIsNone(choose(state,8192,499,now))
        self.assertEqual(choose(state,8192,500,now),'new_samples')
        self.assertIsNone(choose(state,8192,0,now+8*self.agent.DAY))
        self.assertEqual(choose(state,8192,1,now+7*self.agent.DAY),'weekly')
        state['degraded'] = True
        self.assertIsNone(choose(state,8192,11,now))
        self.assertEqual(choose(state,8192,12,now),'regression')

    def test_power_idle_and_starvation(self):
        for power, idle, days, expected in [
                ('AC Power',119,0,False), ('AC Power',120,0,True),
                ('Battery Power 90%',200,0,False), ('Battery Power 49%',200,1,False),
                ('Battery Power 50%',0,1,True), ('AC Power',0,1,True)]:
            with self.subTest(power=power,idle=idle,days=days):
                with patch.object(self.agent.subprocess,'check_output',
                                  side_effect=[power, f'"HIDIdleTime" = {idle*10**9}']):
                    self.assertEqual(self.agent.ready(days*self.agent.DAY),expected)

    def test_accelerator_failure_retries_on_cpu_without_stale_output(self):
        for cause in ('interrupted','RuntimeError','ImportError'):
            with self.subTest(cause=cause), tempfile.TemporaryDirectory() as tmp:
                home = Path(tmp)
                (home/'trainer').mkdir()
                self.assertEqual(self.agent.preferred_backend(home),'cpu')
                (home/'trainer/backend').write_text('mlx')
                target = home/'challenger'
                state = {'attempt':'mlx'} if cause=='interrupted' else {}
                def train(rows,key,path,device,**kwargs):
                    if device=='mlx':
                        path.write_bytes(b'incomplete')
                        raise RuntimeError('GPU unavailable')
                    self.assertFalse(path.exists())
                    return {'device':device}
                module=Mock()
                module.train.side_effect=train
                error=ImportError() if cause=='ImportError' else None
                with patch.dict(sys.modules,torch=Mock()), patch.object(
                        self.agent,'load_module',side_effect=error) as loader:
                    report=self.agent.fit_challenger(module,[],b'',target,home,state)
                self.assertEqual(report,dict(device='cpu',fallback_reason=cause,fallback_from='mlx'))
                self.assertNotIn('attempt',state)
                self.assertEqual(loader.call_count, int(cause!='interrupted'))

    def test_invalid_backend_name_cannot_select_a_module(self):
        with tempfile.TemporaryDirectory() as tmp:
            home=Path(tmp)
            (home/'trainer').mkdir()
            (home/'trainer/backend').write_text('../other')
            self.assertEqual(self.agent.preferred_backend(home),'cpu')
