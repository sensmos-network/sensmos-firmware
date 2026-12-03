'use strict';
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { execFileSync } = require('node:child_process');

const src = path.resolve(__dirname, '../src');

function section(file, first, next) {
    const text = fs.readFileSync(path.join(src, file), 'utf8');
    const start = text.indexOf(first);
    const end = next ? text.indexOf(next, start + first.length) : text.length;
    if (start < 0 || end < 0) throw Error(`Missing C++ section ${file}: ${first}`);
    return text.slice(start, end);
}

function compile(t, code) {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'sensmos-fw-test-'));
    t.after(() => fs.rmSync(dir, { recursive: true, force: true }));
    const cpp = path.join(dir, 'test.cpp');
    const out = path.join(dir, process.platform === 'win32' ? 'test.exe' : 'test');
    fs.writeFileSync(cpp, code);
    const options = { cwd: dir, encoding: 'utf8', windowsHide: true };
    if (process.platform === 'win32' && !process.env.CXX) {
        const vswhere = path.join(process.env['ProgramFiles(x86)'], 'Microsoft Visual Studio/Installer/vswhere.exe');
        const install = execFileSync(vswhere, ['-latest', '-products', '*', '-requires',
            'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property', 'installationPath'], options).trim();
        const setup = path.join(install, 'VC/Auxiliary/Build/vcvars64.bat');
        fs.writeFileSync(path.join(dir, 'build.cmd'), [
            '@echo off', `set "PATH=${path.dirname(vswhere)};%PATH%"`, `call "${setup}" >nul || exit /b 1`,
            `cl /nologo /std:c++20 /utf-8 /EHsc /I"${src}" test.cpp /Fe:test.exe`,
        ].join('\r\n'));
        execFileSync(process.env.ComSpec, ['/d', '/c', '.\\build.cmd'], options);
    } else {
        execFileSync(process.env.CXX || 'c++', ['-std=c++20', '-I', src, cpp, '-o', out], options);
    }
    return (args = [], input = '') => execFileSync(out, args, { ...options, input });
}

module.exports = { compile, section };
