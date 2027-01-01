#!/usr/bin/env python3
"""Check linked MSP guard routes and focused consumer firmware stack budgets."""
import argparse
from functools import lru_cache
import json
from pathlib import Path
import re
import subprocess


def validate(disassembly, physical):
    functions = {}
    current = None
    for line in disassembly.splitlines():
        label = re.fullmatch(r'[0-9a-f]+ <([^>]+)>:', line)
        if label:
            current = label[1]
            functions[current] = []
        elif current:
            functions[current].append(line)
    installer = 'runtime_init_per_core_install_stack_guard'
    snapshot = 'wsprry_stack_guard_snapshot'
    callers = set()
    writes = []
    for name, lines in functions.items():
        for line in lines:
            if re.search(r'\bmsr\s+MSPLIM,', line, re.IGNORECASE):
                writes.append(name)
            if re.search(r'\b(?:bl|b\.w)\s+[0-9a-f]+ <' + installer + r'>', line):
                callers.add(name)
    expected = {'runtime_init'} | ({'core1_wrapper'} if physical else set())
    if callers != expected:
        raise ValueError('Stack guard startup routes differ: ' + repr(sorted(callers)))
    if writes != [installer]:
        raise ValueError('Unexpected or missing MSPLIM writer: ' + repr(writes))
    body = '\n'.join(functions.get(snapshot, ()))
    for register in ('MSPLIM', 'MSP', 'CONTROL'):
        if not re.search(r'\bmrs\s+\w+,\s*' + register + r'\b', body, re.IGNORECASE):
            raise ValueError('Missing stack register readback: ' + register)
    if not re.search(r'\bisb\b', '\n'.join(functions.get(installer, ()))):
        raise ValueError('Missing post-install synchronization')
    # The application poll also runs inside authenticated Stop/release. An
    # aggregate receipt-array assignment once reserved over 6 KiB here and
    # overflowed the nested USB path despite both MSP guards being installed.
    # Standalone diagnostic images do not link this application function.
    tone_poll = functions.get('_ZN10wsprrypico11application8TestTone4pollEv')
    tone_stack = None
    if tone_poll is not None:
        tone_stack = sum(int(match[1]) for line in tone_poll
                         if (match := re.search(
                             r'\bsub(?:\.w|w)?\s+sp,\s*(?:sp,\s*)?#(\d+)', line)))
        if tone_stack > 1536:
            raise ValueError('Test Tone poll stack adjustment exceeds 1536 bytes: ' + str(tone_stack))
    return {'startup_callers': sorted(callers), 'msplim_writers': writes,
            'test_tone_poll_stack_adjustment_bytes': tone_stack,
            'scope': 'Linked guard routes and poll stack adjustments; no whole-call-chain or target qualification'}


# Only the ordinary consumer image binds this callback to physical USB control.
# Count complete frames even for sibling branches (a conservative overestimate).
def progress_budget(disassembly):
    functions = {}
    for line in disassembly.splitlines():
        label = re.fullmatch(r'[0-9a-f]+ <(.+)>:', line)
        if label:
            name = label[1]
            functions[name] = []
        elif functions:
            functions[name].append(line)

    def resolve(fragment):
        matches = [n for n in functions if fragment in n]
        if len(matches) != 1:
            raise ValueError('Unresolved progress symbol: ' + fragment)
        return matches[0]

    @lru_cache(None)
    def frame(name):
        size = 0
        for line in functions[name]:
            if re.search(r'\b(?:push(?:\.w)?\s+|stmdb\s+sp!,\s*)\{', line):
                registers = re.search(r'\{([^}]+)\}', line)[1]
                if '-' in registers:
                    raise ValueError('Unresolved register list: ' + line)
                size += 4 * len(registers.split(','))
            elif re.search(r'\bsub(?:w|\.w)?\s+sp,', line):
                amount = re.search(r'\bsp,\s*(?:sp,\s*)?#(\d+)', line)
                if not amount:
                    raise ValueError('Unresolved stack adjustment: ' + line)
                size += int(amount[1])
            elif match := re.search(r'\bvpush\s+\{d(\d+)(?:-d(\d+))?\}', line):
                size += 8 * (1 + int(match[2] or match[1]) - int(match[1]))
            elif re.search(r'\b(?:add(?:w|\.w)?\s+sp,\s*(?:sp,\s*)?(?:r[0-9]+|ip|sl|fp)\b|'
                           r'vpush|vstmdb\s+sp!|str\w*(?:\.w)?\s+[^;]+\[sp, #-\d+\]!|mov\s+sp,)', line):
                raise ValueError('Unresolved stack operation: ' + line)
        return size

    def calls(caller, callee):
        return any(re.search(r'\b(?:bl|b(?:\.w|\.n)?)\s+[0-9a-f]+ <' +
                             re.escape(callee) + r'>', line) for line in functions[caller])

    def edge(caller, callee):
        if not calls(caller, callee):
            raise ValueError('Unresolved progress call from ' + caller + ' to ' + callee)

    if 'main' not in functions:
        raise ValueError('Unresolved progress entry')
    receive, dispatch, invoke, adapter, handle, current, read, candidate = map(resolve, (
        '::ManagementEndpoint::receive(', '::ManagementEndpoint::dispatch()',
        'HttpRequest const&, unsigned long long)#1}>::_M_invoke',
        'HttpRequest const&, unsigned long long)#1}::operator', '::BrowserApi::handle(',
        '::BrowserApi::handle_current(', '::BrowserApi::progress_readback(', '::Progress::candidate('))
    if calls(current, current):
        raise ValueError('Recursive progress dispatch: ' + current)
    validator = resolve('::valid_config_combination(')
    resource = resolve('::BrowserApi::handle_resource(')
    prepare = resolve('::BrowserApi::prepare_progress(')
    update = resolve('::BrowserApi::save_progress(')
    scheduler = resolve('::Scheduler::command[')
    station = resolve('::LocalSettings::station_save[')
    save = resolve('::Store::save_config(')
    parse = resolve('::parse_config(')
    publish = resolve('::Store::publish_signal(')
    gps, si, filters = map(resolve, ('::validate_gps[', '::validate_si5351(', '::validate_filters['))
    pin = 'wsprrypico::hardware::validate(wsprrypico::hardware::PinPlan const&)'
    usb = ['main', receive, dispatch, invoke, adapter, handle, current]
    native = ['main', *map(resolve, (
        '::PicoBootstrapServer::poll(', '::PicoHttpServer::poll(', '::PicoHttpServer::step(',
        '::PicoBootstrapServer::handle_client(', '::PicoBootstrapServer::dispatch(',
        '::ConsumerRadioApi::handle(', '::ConsumerRadioApi::exchange(')), handle, current]
    if pin not in functions:
        raise ValueError('Unresolved pin validator')
    # The HTTP step and USB endpoint each use a bound callback. Check the
    # indirect branch and count both the caller and the target in full.
    def verify(path):
        for caller, callee in zip(path, path[1:]):
            if caller in (dispatch, native[3]):
                if not any(re.search(r'\bblx\s+r\d+', line) for line in functions[caller]):
                    raise ValueError('Unresolved indirect dispatch: ' + caller)
            else:
                edge(caller, callee)

    verify(usb)
    verify(native)
    verify([current, prepare, candidate])
    verify([resource, update, read])
    verify([current, resource, read, candidate, validator, gps, si, filters, pin])
    verify([resource, station, save, parse, validator])
    verify([resource, scheduler, save, publish, *map(resolve, (
        '::state_record(', '::stored_config(', '::serialize_config[', '::serialize_gps['))])
    for caller in (current, resource, prepare):
        for callee in (handle, current, resource, prepare):
            if caller == current and callee in (resource, prepare):
                continue
            if calls(caller, callee):
                raise ValueError('Recursive progress dispatch: ' + caller)
    # Re-evaluate alternative candidate branches, including serialization, pin
    # parsing, and nested allocation validators. Optimized-away helpers have
    # their storage counted in the caller. An unexpected cycle needs review.
    @lru_cache(None)
    def validation_branches(caller):
        children = set()
        for line in functions[caller]:
            call = re.search(r'\b(?:bl|b(?:\.w|\.n)?)\s+[0-9a-f]+ <(.*)>', line)
            if call and call[1].startswith(('wsprrypico::standalone::', 'wsprrypico::hardware::')):
                if call[1] in functions:
                    children.add(call[1])
                elif '+0x' not in call[1] and '-0x' not in call[1]:
                    raise ValueError('Unresolved candidate callee: ' + call[1])
        return children

    def deepest(caller, ancestors):
        if caller in ancestors:
            raise ValueError('Unresolved recursive candidate path: ' + caller)
        best = max((deepest(child, ancestors | {caller}) for child in validation_branches(caller)),
                   key=lambda result: result[0], default=(0, []))
        return frame(caller) + best[0], [caller] + best[1]

    # Draft construction returns before persistence. Store validation and
    # journal serialization are alternatives, as are the two writers.
    _, draft = deepest(candidate, set())
    _, persistence = deepest(save, set())

    def budget(label, path):
        frames = [frame(n) for n in path]
        usable = 32768 - 4096  # Exclude MSPLIM reserve, then retain IRQ/helper margin.
        margin = usable - sum(frames)
        if margin < 4096:
            raise ValueError(f'{label} stack headroom {margin} < 4096 bytes (frames {frames})')
        return {'symbols': path, 'frames_bytes': frames, 'measured_bytes': sum(frames),
                'usable_bytes': usable, 'remaining_bytes': margin, 'required_remaining_bytes': 4096}

    paths = {'read': [resource, read] + draft, 'prepare': [prepare] + draft,
             'autosave': [resource, update, read] + draft,
             'station': [resource, station] + persistence,
             'scheduler': [resource, scheduler] + persistence}
    results = {carrier + '_' + phase: budget(carrier + ' ' + phase, prefix + suffix)
               for carrier, prefix in [('usb', usb), ('native', native)]
               for phase, suffix in paths.items()}
    return dict(results['usb_read'], routes={
        key: {field: value for field, value in result.items() if field != 'symbols'}
        for key, result in results.items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path)
    parser.add_argument('--physical', action='store_true')
    parser.add_argument('--usb-progress', action='store_true')
    args = parser.parse_args()
    disassembly = subprocess.check_output(['arm-none-eabi-objdump', '-d', str(args.elf)], text=True)
    result = validate(disassembly, args.physical)
    if args.usb_progress:
        symbols = subprocess.check_output(['arm-none-eabi-nm', '-n', str(args.elf)], text=True)
        bounds = {name: int(address, 16) for address, name in
                  re.findall(r'^(\w+) \w (__StackTop|__StackBottom)$', symbols, re.M)}
        if len(bounds) != 2 or bounds['__StackTop'] - bounds['__StackBottom'] != 32768:
            raise ValueError('Unexpected linked core 0 stack allocation')
        guard = re.search(r'(?m)^[0-9a-f]+ <runtime_init_per_core_install_stack_guard>:\n'
                          r'((?:[^\n]+\n)+)', disassembly)
        if not guard or not re.search(r'\badd(?:w|\.w)?\s+\w+,\s*r0,\s*#4096\b', guard[1]):
            raise ValueError('Unexpected linked core 0 stack reserve')
        result['usb_progress'] = progress_budget(subprocess.check_output(
            ['arm-none-eabi-objdump', '-Cd', str(args.elf)], text=True))
    print(json.dumps(result, sort_keys=True))


if __name__ == '__main__':
    main()
