"""检查易遗漏的后台定时器与工作任务交接，配合 home_capacity 的导航测试。"""

from pathlib import Path
import re
import unittest


APPS = Path(__file__).resolve().parents[2] / 'main' / 'apps'


def app_source(name):
    return (APPS / f'app_{name}' / f'app_{name}.c').read_text(encoding='utf-8')


def body(source, callback):
    return re.search(rf'\b{callback}\([^;{{}}]*\)\s*\{{(.*?)\n\}}', source, re.S)[1]


class ForegroundResourcesTest(unittest.TestCase):
    def test_pause_stops_secondary_work(self):
        for name, cleanup in (
            ('home', 'lv_timer_delete(s_build_timer)'),
            ('home', 'for (size_t i = 0; i < s_native_pages; ++i) drop_cache(i)'),
            ('home', 'clear_packages()'),
            ('log', 'lv_timer_delete(s_follow_timer)'),
            ('timer', 'lv_timer_delete(s_beep_timer)'),
            ('music', 'fw_ui_stage_stop(s_stage)'),
            ('recorder', 'fw_ui_stage_stop(s_stage)'),
            ('file', 'fw_ui_stage_stop(s_stage)'),
            ('editor', 'close_open_page()'),
        ):
            with self.subTest(app=name, cleanup=cleanup):
                source = app_source(name)
                pause = re.search(r'\.on_pause\s*=\s*(\w+)', source)[1]
                self.assertIn(cleanup, body(source, pause))

    def test_home_cache_cleanup_helper(self):
        source = app_source('home')
        cleanup = body(source, 'drop_cache')
        self.assertIn('lv_draw_buf_destroy(s_bitmap[page])', cleanup)
        self.assertIn('s_bitmap[page] = NULL', cleanup)
        self.assertIn('drop_cache(p)', body(source, 'clear_packages'))

    def test_recorder_keeps_running_job_alive_until_handoff(self):
        source = app_source('recorder')
        pause = body(source, 'recorder_on_pause')
        self.assertRegex(pause, r'if \(atomic_load\(&s_scan->done\)\)\s*\{\s*'
                                r'free\(s_scan->rows\);\s*free\(s_scan\);')
        self.assertIn('atomic_store(&s_scan->cancelled, true)', pause)
        worker = body(source, 'scan_task')
        self.assertRegex(worker, r'if \(atomic_load\(&job->cancelled\)\)\s*\{\s*'
                                 r'free\(job->rows\);\s*free\(job\);')

    def test_file_completion_only_rescans_while_visible(self):
        completion = body(app_source('file'), 'op_done_async')
        self.assertIn('fw_app_mgr_is_foreground("File")', completion)
        self.assertIn('if (visible) scan();', completion)


if __name__ == '__main__':
    unittest.main()
