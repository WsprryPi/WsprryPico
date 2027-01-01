#!/usr/bin/env python3
import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from check_stack_guards import progress_budget, validate

BASE = '''10000100 <runtime_init>:
10000100: f000 f880 bl 10000200 <runtime_init_per_core_install_stack_guard>
10000200 <runtime_init_per_core_install_stack_guard>:
10000200: f380 880a msr MSPLIM, r0
10000204: f3bf 8f6f isb sy
10000300 <wsprry_stack_guard_snapshot>:
10000300: f3ef 800a mrs r0, MSPLIM
10000304: f3ef 8108 mrs r1, MSP
10000308: f3ef 8214 mrs r2, CONTROL
'''
CORE1 = '''10000400 <core1_wrapper>:
10000400: f7ff ff00 bl 10000200 <runtime_init_per_core_install_stack_guard>
'''


class GuardImageTests(unittest.TestCase):
    def test_both_startup_shapes(self):
        self.assertEqual(validate(BASE, False)['startup_callers'], ['runtime_init'])
        self.assertEqual(validate(BASE + CORE1, True)['startup_callers'], ['core1_wrapper', 'runtime_init'])

    def test_missing_worker_guard(self):
        with self.assertRaisesRegex(ValueError, 'startup'):
            validate(BASE, True)

    def test_missing_register_readbacks(self):
        for register in ('MSPLIM', 'MSP', 'CONTROL'):
            broken = '\n'.join(line for line in (BASE + CORE1).splitlines()
                               if not ('mrs ' in line and line.endswith(', ' + register)))
            with self.subTest(register=register), self.assertRaisesRegex(ValueError, 'readback'):
                validate(broken, True)

    def test_foreground_can_neither_install_nor_disable_guard(self):
        for operation in ('bl 10000200 <runtime_init_per_core_install_stack_guard>', 'msr MSPLIM, r0'):
            with self.subTest(operation=operation), self.assertRaises(ValueError):
                validate(BASE + CORE1 + '10000500 <foreground>:\n10000500: f000 8800 ' + operation, True)

    def test_missing_write_or_barrier(self):
        for fragment in ('msr MSPLIM, r0', 'isb sy'):
            with self.subTest(fragment=fragment), self.assertRaises(ValueError):
                validate((BASE + CORE1).replace(fragment, 'nop'), True)

    def test_nested_tone_poll_stack_budget(self):
        label = '10000500 <_ZN10wsprrypico11application8TestTone4pollEv>:\n'
        small = label + '10000500: b082 sub sp, #8\n10000502: f5ad 7d80 sub.w sp, sp, #256\n'
        self.assertEqual(validate(BASE + small, False)['test_tone_poll_stack_adjustment_bytes'], 264)
        for instruction in ('sub.w sp, sp, #6560', 'subw sp, sp, #2048', 'sub sp, #2048'):
            with self.subTest(instruction=instruction), self.assertRaisesRegex(ValueError, 'Test Tone poll'):
                validate(BASE + label + '10000500: f5ad 5dcd ' + instruction, False)


class ProgressBudgetTests(unittest.TestCase):
    def setUp(self):
        self.names = [
            'main', 'usb::ManagementEndpoint::receive(int)', 'usb::ManagementEndpoint::dispatch()',
            'HttpRequest const&, unsigned long long)#1}>::_M_invoke',
            'HttpRequest const&, unsigned long long)#1}::operator()', 'network::BrowserApi::handle(int)',
            'network::BrowserApi::handle_current(int)', 'network::BrowserApi::handle_resource(int)',
            'network::BrowserApi::progress_readback(int)',
            'wsprrypico::standalone::Progress::candidate(int)', 'wsprrypico::standalone::valid_config_combination(int)',
            'wsprrypico::hardware::validate_gps[abi:cxx11]()', 'wsprrypico::hardware::validate_si5351(int)',
            'wsprrypico::hardware::validate_filters[abi:cxx11]()',
            'wsprrypico::hardware::validate(wsprrypico::hardware::PinPlan const&)']
        native = ['network::' + name + '(int)' for name in (
            'PicoBootstrapServer::poll', 'PicoHttpServer::poll', 'PicoHttpServer::step',
            'PicoBootstrapServer::handle_client', 'PicoBootstrapServer::dispatch',
            'ConsumerRadioApi::handle', 'ConsumerRadioApi::exchange')]
        self.update = 'network::BrowserApi::save_progress(int)'
        self.prepare = 'network::BrowserApi::prepare_progress(int)'
        self.station = 'provisioning::LocalSettings::station_save[abi:cxx11](int)'
        self.command = 'wsprrypico::standalone::Scheduler::command[abi:cxx11](int)'
        save = 'wsprrypico::standalone::Store::save_config(int)'
        parse = 'wsprrypico::standalone::parse_config(int)'
        self.publish = 'wsprrypico::standalone::Store::publish_signal(int)'
        serialization = ['wsprrypico::standalone::state_record(int)',
                         'wsprrypico::standalone::stored_config(int)',
                         'wsprrypico::standalone::serialize_config[abi:cxx11](int)',
                         'wsprrypico::hardware::serialize_gps[abi:cxx11](int)']
        self.exchange = native[-1]
        edges = {}
        for path in (self.names, ['main', *native, self.names[5]],
                     [self.names[7], self.update, self.names[8]],
                     [self.names[6], self.prepare, self.names[9]],
                     [self.names[7], self.station, save, parse, self.names[10]],
                     [self.names[7], self.command, save, self.publish, *serialization]):
            for caller, callee in zip(path, path[1:]):
                edges.setdefault(caller, []).append(callee)
        self.image = ''
        for name in dict.fromkeys([*edges, serialization[-1], self.names[-1]]):
            self.image += f'1000 <{name}>:\n1000: b500 push {{r4, lr}}\n'
            if name in (self.names[2], native[2]):
                self.image += '1002: 47a0 blx r4\n'
            else:
                for callee in edges.get(name, []):
                    self.image += f'1002: f000 f000 bl 1000 <{callee}>\n'

    def test_native_apply_and_persistence(self):
        routes = progress_budget(self.image)['routes']
        self.assertEqual(len(routes), 10)
        for name in (self.exchange, self.update, self.prepare, self.station, self.command, self.publish):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, 'headroom'):
                site = f'1000 <{name}>:\n'
                progress_budget(self.image.replace(site, site + '1000: b082 sub sp, #24576\n'))
        site = f'1000 <{self.names[6]}>:\n'
        with self.assertRaisesRegex(ValueError, 'Recursive'):
            progress_budget(self.image.replace(site, site + f'1000: f000 f000 bl 1000 <{self.names[6]}>\n'))
        site = f'1000 <{self.names[7]}>:\n'
        with self.assertRaisesRegex(ValueError, 'Recursive'):
            progress_budget(self.image.replace(site, site + f'1000: f000 f000 bl 1000 <{self.names[6]}>\n'))
        with self.assertRaisesRegex(ValueError, 'Unresolved'):
            progress_budget(self.image.replace('::Store::save_config(', '::Store::other('))

    def test_consumers_and_alternative_branches(self):
        self.assertEqual(progress_budget(self.image)['measured_bytes'], 8 * len(self.names))
        site = '1000 <' + self.names[9] + '>:\n'
        image = self.image.replace(site, site + '1004: f000 f000 bl 1000 <wsprrypico::hardware::alternative()>\n')
        image += '1000 <wsprrypico::hardware::alternative()>:\n1000: f5ad 7d80 sub.w sp, sp, #24576\n'
        with self.assertRaisesRegex(ValueError, 'headroom'):
            progress_budget(image)
        with self.assertRaisesRegex(ValueError, 'Unresolved'):
            progress_budget(self.image.replace('blx r4', 'nop'))
        with self.assertRaisesRegex(ValueError, 'Unresolved'):
            progress_budget(self.image.replace('::validate_gps[', '::renamed_gps['))

    def test_frame_accounting_and_protected_reserve(self):
        extra = '1002: ed2d 8b02 vpush {d8-d9}\n1006: b082 sub sp, #8\n'
        self.assertEqual(progress_budget(self.image + extra)['measured_bytes'], 8 * len(self.names) + 24)
        with self.assertRaisesRegex(ValueError, 'Unresolved stack'):
            progress_budget(self.image + '1002: 44a5 add sp, r4\n')
        routes = progress_budget(self.image)['routes']
        limit = min(route['remaining_bytes'] for route in routes.values()) - 4096
        for adjustment in (limit, limit + 4):
            image = self.image.replace('1000 <main>:', f'1000 <main>:\n1002: f5ad 7d80 sub.w sp, sp, #{adjustment}')
            if adjustment == limit:
                self.assertEqual(min(r['remaining_bytes'] for r in progress_budget(image)['routes'].values()), 4096)
            else:
                with self.assertRaisesRegex(ValueError, 'headroom'):
                    progress_budget(image)


if __name__ == '__main__':
    unittest.main()
