"""Synthetic little-endian tracefs pages, with completion on a different CPU."""
import json
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

PARSER = Path(__file__).with_name('nvmcmdparse').resolve()

def fmt(fields):
    return ''.join(f'field: {typ} {name}; offset:{offset}; size:{size}; signed:0;\n'
                   for typ,name,offset,size in fields)

class CaptureTest(unittest.TestCase):
    def test_cross_cpu_fdp_and_loss(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefix = tmp+'/run'
            path = prefix+'.nvmcmdtrace.'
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
            meta['loss']=1
            manifest.write_text(json.dumps(meta))
            self.assertEqual(subprocess.run(cmd,capture_output=True).returncode,2)
            Path(path+'0').write_bytes(b'x')
            self.assertNotEqual(subprocess.run(cmd,capture_output=True).returncode,0)

if __name__=='__main__': unittest.main()
