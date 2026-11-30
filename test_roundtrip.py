"""Synthetic little-endian tracefs pages, with completion on a different CPU."""
import io
import threading
from transport import capture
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
            filtered = subprocess.run(cmd+['--fdp'],capture_output=True,text=True,check=True)
            self.assertEqual(filtered.stdout, result.stdout)
            setup_file = Path(path+'0')
            original = setup_file.read_bytes()
            ordinary_write = bytearray(original)
            # Keep DSPEC=5 but clear DTYPE in CDW12.
            struct.pack_into('<I', ordinary_write, 16+4+20+8, 7)
            setup_file.write_bytes(ordinary_write)
            all_writes = subprocess.run(cmd,capture_output=True,text=True,check=True)
            self.assertIn('4096,8,,123', all_writes.stdout)
            only_fdp = subprocess.run([PARSER,'-i',prefix,'--fdp'],capture_output=True,text=True,check=True)
            self.assertEqual(len(only_fdp.stdout.splitlines()), 1)
            setup_file.write_bytes(original)
            instance = Path(tmp)/'instance'
            for cpu in range(2):
                directory = instance/f'per_cpu/cpu{cpu}'
                directory.mkdir(parents=True)
                (directory/'trace_pipe_raw').write_bytes(Path(path+str(cpu)).read_bytes())
                (directory/'stats').write_text('overrun: 0\ncommit overrun: 0\ndropped events: 0\n')
            stream = io.BytesIO()
            stopped = threading.Event()
            timer = threading.Timer(.15,stopped.set)
            timer.start()
            capture(instance,meta,prefix,stream,stopped,None,False)
            timer.join()
            self.assertEqual((instance/'tracing_on').read_text(),'0')
            pipe_cmd=[PARSER,'-i','-','--strict','--format','csv']
            piped=subprocess.run(pipe_cmd,input=stream.getvalue(),capture_output=True,check=True)
            self.assertEqual(piped.stdout.decode(),result.stdout)
            truncated=subprocess.run(pipe_cmd,input=stream.getvalue()[:-1],capture_output=True)
            self.assertNotEqual(truncated.returncode,0)
            for legacy in ('nvmcmdtrace','nvtrace'):
                for part in ('meta','0','1'):
                    Path(tmp+'/old.'+legacy+'.'+part).write_bytes(Path(path+part).read_bytes())
                old=subprocess.run([PARSER,'-i',tmp+'/old','--strict','--format','csv'],capture_output=True,check=True)
                self.assertEqual(old.stdout.decode(),result.stdout)
                for part in ('meta','0','1'):
                    Path(tmp+'/old.'+legacy+'.'+part).unlink()
            meta['loss']=1
            manifest.write_text(json.dumps(meta))
            self.assertEqual(subprocess.run(cmd,capture_output=True).returncode,2)
            Path(path+'0').write_bytes(b'x')
            self.assertNotEqual(subprocess.run(cmd,capture_output=True).returncode,0)

if __name__=='__main__': unittest.main()
