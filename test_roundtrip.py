"""Synthetic little-endian tracefs pages, with completion on a different CPU."""
import json
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

PARSER = Path(__file__).with_name('nvmeparse').resolve()

def fmt(fields):
    return ''.join(f'field: {typ} {name}; offset:{offset}; size:{size}; signed:0;\n'
                   for typ,name,offset,size in fields)

class CaptureTest(unittest.TestCase):
    def test_cross_cpu_fdp_and_loss(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefix = tmp+'/run'
            path = prefix+'.nvmetrace.'
            common = [('u16','common_type',0,2),('int','ctrl_id',4,4),
                      ('int','qid',8,4),('u16','cid',12,2)]
            setup = fmt(common+[('u8','opcode',14,1),('u32','nsid',16,4),('u8','cdw10[24]',20,24)])
            complete = fmt(common+[('u16','status',14,2),('u8','retries',16,1)])
            meta = dict(version=1,endian='little',page=4096,nsid=3,loss=0,
                        header=fmt([('u64','timestamp',0,8),('long','commit',8,8),('char','data',16,4080)]),
                        formats=dict(setup='ID: 1\n'+setup,complete='ID: 2\n'+complete),cpus={})
            for cpu in range(2):
                data = bytearray(20 if cpu else 44)
                struct.pack_into('<H2xIIH',data,0,cpu+1,0,4,7)
                if cpu==0:
                    struct.pack_into('<BxIQII',data,14,1,3,4096,2<<20|7,5<<16)
                event = struct.pack('<I',len(data)//4)+data
                page = struct.pack('<QQ',100+cpu*123,len(event))+event
                Path(path+str(cpu)).write_bytes(page.ljust(4096,b'\0'))
                meta['cpus'][str(cpu)] = dict(bytes=4096)
            manifest=Path(path+'meta')
            manifest.write_text(json.dumps(meta))
            cmd=[PARSER,'-i',prefix,'--strict','--format','csv']
            result=subprocess.run(cmd,capture_output=True,text=True,check=True)
            self.assertIn('123,1,0,4,7,complete,3,1,4096,8,5,123,0,0',result.stdout)
            Path(prefix).write_text("unrelated file sharing the prefix")
            base = [PARSER, '--input-directory', tmp, '--input', 'run', '-q']
            formatted = subprocess.run(
                base + ['-f', r'%T.%t %a %02c %{qid} %%\n',
                        '-F', r'C,%a %{cid} %{setup_complete_ns} %{plid}\n'],
                capture_output=True, text=True, check=True)
            self.assertEqual(formatted.stdout, '0.000000000 S 00 4 %\nC 7 123 5\n')
            self.assertEqual(formatted.stderr, '')
            for args in (['-f', '%'], ['-F', 'Q,x'], ['-f', '%{unknown}'],
                         ['-f', '%99999c'], ['-d', '-']):
                self.assertNotEqual(subprocess.run(base+args,capture_output=True).returncode, 0)
            merged = Path(tmp)/'events.bin'
            dump = subprocess.run(base + ['--dump-binary', merged, '--no-text-output'],
                                  capture_output=True, check=True)
            self.assertFalse(dump.stdout)
            # Compare raw payloads as well as the decoded view after replay.
            blob = merged.read_bytes()
            self.assertEqual(blob[:8], b'NVMDMP1\n')
            offset = 8
            payloads = []
            while offset < len(blob):
                kind, cpu, length = struct.unpack_from('<cII', blob, offset)
                offset += 9
                if kind == b'R':
                    payloads.append((cpu, blob[offset+8:offset+length]))
                offset += length
            self.assertEqual(payloads, [(cpu, Path(path+str(cpu)).read_bytes()[20:20+size])
                                        for cpu,size in [(0,44),(1,20)]])
            replay = subprocess.run([PARSER, '-D', tmp, '-i', merged.name, '--format', 'csv'],
                                    capture_output=True, text=True, check=True)
            self.assertEqual(replay.stdout, result.stdout)
            bad = subprocess.run([PARSER, '-i', '-'], input=merged.read_bytes()[:-1],
                                 capture_output=True)
            self.assertNotEqual(bad.returncode, 0)
            setup_file = Path(path+'0')
            original = setup_file.read_bytes()
            ordinary_write = bytearray(original)
            # Keep DSPEC=5 but clear DTYPE in CDW12.
            struct.pack_into('<I', ordinary_write, 16+4+20+8, 7)
            setup_file.write_bytes(ordinary_write)
            all_writes = subprocess.run(cmd,capture_output=True,text=True,check=True)
            self.assertIn('4096,8,,123', all_writes.stdout)
            setup_file.write_bytes(original)
            # Admin opcode 0x02 is Get Log Page, including for NSID zero.
            admin = tmp+'/admin'
            for cpu in range(2):
                page = bytearray(Path(path+str(cpu)).read_bytes())
                struct.pack_into('<I',page,28,0)  # QID
                if cpu == 0:
                    page[34] = 2
                    struct.pack_into('<I',page,36,0)  # controller-wide NSID
                Path(admin+'.nvmetrace.'+str(cpu)).write_bytes(page)
            Path(admin+'.nvmetrace.meta').write_text(json.dumps(meta))
            args = [PARSER,admin,'--qid','0','--strict','-q','-f',r'%a,%{nsid},%{opcode},%d,%{nlb},%{plid}\n']
            rows = subprocess.run(args,capture_output=True,text=True,check=True).stdout
            self.assertEqual(rows,'S,0,2,,,\nC,0,2,,,\n')
            self.assertEqual(subprocess.run(args+['-a','read'],capture_output=True,check=True).stdout,b'')
            instance = Path(tmp)/'instance'
            for cpu in range(2):
                directory = instance/f'per_cpu/cpu{cpu}'
                directory.mkdir(parents=True)
                (directory/'trace_pipe_raw').write_bytes(Path(path+str(cpu)).read_bytes())
                (directory/'stats').write_text('overrun: 0\ncommit overrun: 0\ndropped events: 0\n')
            (instance/'tracing_on').write_text('0')
            fixture = PARSER.parent/'tests/capture_fixture'
            collector = [fixture,instance,manifest]
            # Exercise -D through the real CLI, including its later debugfs probe.
            root = Path(tmp)/'debugfs'/'tracing'
            (root/'instances').mkdir(parents=True)
            (root/'events').mkdir()
            (root/'events/header_page').write_text(meta['header'])
            cli_instance = root/'instances/nvmetrace-XXXXXX'
            cli_instance.symlink_to(instance, target_is_directory=True)
            (instance/'buffer_subbuf_size_kb').write_text('4')
            (instance/'buffer_size_kb').touch()
            (instance/'trace_clock').touch()
            for action,event in [('setup','nvme_setup_cmd'),('complete','nvme_complete_rq')]:
                entry = instance/'events/nvme'/event
                entry.mkdir(parents=True)
                (entry/'format').write_text(meta['formats'][action])
                (entry/'filter').touch()
                (entry/'enable').touch()
            (Path(tmp)/'traces'/'nested').mkdir(parents=True)
            subprocess.run([PARSER.parent/'tests/trace_cli','-d','/dev/null','-r','debugfs',
                            '-D','traces','-o','nested/run','-w','1','-b','4','--snapshot'],
                           cwd=tmp,capture_output=True,check=True)
            relative = subprocess.run([PARSER,'-D','traces','-i','nested/run','--strict',
                                       '--format','csv'],cwd=tmp,capture_output=True,check=True)
            self.assertEqual(relative.stdout.decode(),result.stdout)
            stream = subprocess.run(collector+['-', 'stream'],capture_output=True,check=True).stdout
            merged_pipe = subprocess.run([PARSER,'-i','-','-O','-d','-'], input=stream,
                                         capture_output=True,check=True)
            from_pipe = subprocess.run([PARSER,'-i','-','--format','csv'],
                                       input=merged_pipe.stdout,capture_output=True,check=True)
            self.assertEqual(from_pipe.stdout.decode(), result.stdout)
            snapshot = tmp+'/snapshot'
            subprocess.run(collector+[snapshot,'snapshot'],capture_output=True,check=True)
            saved = subprocess.run([PARSER,'-i',snapshot,'--strict','--format','csv'],capture_output=True,check=True)
            self.assertEqual(saved.stdout.decode(), result.stdout)
            self.assertEqual((instance/'tracing_on').read_text(),'0')
            pipe_cmd=[PARSER,'-i','-','--strict','--format','csv']
            piped=subprocess.run(pipe_cmd,input=stream,capture_output=True,check=True)
            self.assertEqual(piped.stdout.decode(),result.stdout)
            truncated=subprocess.run(pipe_cmd,input=stream[:-1],capture_output=True)
            self.assertNotEqual(truncated.returncode,0)
            for legacy in ('nvmcmdtrace','nvtrace'):
                for part in ('meta','0','1'):
                    Path(tmp+'/old.'+legacy+'.'+part).write_bytes(Path(path+part).read_bytes())
                old=subprocess.run([PARSER,'-i',tmp+'/old','--strict','--format','csv'],capture_output=True,check=True)
                self.assertEqual(old.stdout.decode(),result.stdout)
                for part in ('meta','0','1'):
                    Path(tmp+'/old.'+legacy+'.'+part).unlink()
            # Setup and completion on different tasks; the owner of a matched I/O
            # is the setup context, even when reporting only the completion.
            for name in ('setup', 'complete'):
                meta['formats'][name] += fmt([('u16','common_pid',2,2)])
            meta.update(boot_id='fixture-boot', clock='mono', controller='nvme0')
            manifest.write_text(json.dumps(meta))
            for cpu in range(2):
                file = Path(path+str(cpu))
                page = bytearray(file.read_bytes())
                struct.pack_into('<H', page, 22, 42+cpu)
                file.write_bytes(page)
            common_args = [PARSER,'-i',prefix,'--strict','--lba-size','4096']
            window = subprocess.run(common_args+['-w','.000000123:.000000124',
                '-A','2','-f',r'%a %p %{setup_pid} %d %N %S %n %{setup_complete_ns}\n'],
                capture_output=True,text=True,check=True)
            self.assertEqual(window.stdout,'C 43 42 W 32768 32768 64 123\n')
            stats = subprocess.run(common_args+['-S','W','-t'],capture_output=True,text=True,check=True)
            self.assertIn('setup_tid=42 setup=1 read=0 write=1 complete=1',stats.stdout)
            self.assertIn('matched=1 mean_ns=123.0 max_ns=123',stats.stdout)
            self.assertNotEqual(subprocess.run(common_args+['-w','1:1'],capture_output=True).returncode,0)
            self.assertNotEqual(subprocess.run(common_args+['-A','4'],capture_output=True).returncode,0)
            meta['task_names']={'42':'fio-worker','43':'irq-thread'}
            meta['targets']=[dict(ctrl=0,nsid=3,lba_bytes=4096,major=259,minor=2)]
            manifest.write_text(json.dumps(meta))
            task_fmt=subprocess.run([PARSER,prefix,'-a','complete','-q','-f',r'%C %D %M:%m %N\n'],
                                    capture_output=True,text=True,check=True)
            self.assertEqual(task_fmt.stdout,'irq-thread 259,2   259:2 32768\n')
            by_name=subprocess.run([PARSER,prefix,'-S','N'],capture_output=True,text=True,check=True)
            self.assertIn('setup_comm=fio-worker setup=1',by_name.stdout)
            by_bytes=subprocess.run([PARSER,prefix,'-S','W'],capture_output=True,text=True,check=True)
            self.assertIn('write_bytes=32768',by_bytes.stdout)
            payload=subprocess.run([PARSER,prefix,'-a','setup','-q','-f','%P'],capture_output=True,text=True,check=True)
            self.assertEqual(payload.stdout,Path(path+'0').read_bytes()[40:64].hex(' '))
            del meta['targets']
            manifest.write_text(json.dumps(meta))
            other = tmp+'/other'
            other_meta = dict(meta, controller='nvme1')
            other_manifest = Path(other+'.nvmetrace.meta')
            other_manifest.write_text(json.dumps(other_meta))
            for cpu in range(2):
                page = bytearray(Path(path+str(cpu)).read_bytes())
                struct.pack_into('<I',page,24,1)
                struct.pack_into('<Q',page,0,110+123*cpu)
                Path(other+'.nvmetrace.'+str(cpu)).write_bytes(page)
            multi = subprocess.run(common_args+['-i',other,'-q','-f',r'%{ctrl} %a\n'],
                                   capture_output=True,text=True,check=True)
            self.assertEqual(multi.stdout,'0 S\n1 S\n0 C\n1 C\n')
            other_meta['boot_id']='different-boot'
            other_manifest.write_text(json.dumps(other_meta))
            self.assertNotEqual(subprocess.run(common_args+['-i',other],capture_output=True).returncode,0)
            meta['loss']=1
            manifest.write_text(json.dumps(meta))
            self.assertEqual(subprocess.run(cmd,capture_output=True).returncode,2)
            Path(path+'0').write_bytes(b'x')
            self.assertNotEqual(subprocess.run(cmd,capture_output=True).returncode,0)

if __name__=='__main__': unittest.main()
