import fs from 'fs';import rl from 'readline';const G=process.argv[2],ids=new Set()
for(const l of fs.readFileSync(G+'/cities15000.txt','utf8').split('\n'))ids.add(l.split('\t')[0])
for(const l of fs.readFileSync(G+'/admin1.txt','utf8').split('\n'))ids.add(l.split('\t')[3])
for(const l of fs.readFileSync(G+'/countryInfo.txt','utf8').split('\n'))if(l[0]!='#')ids.add(l.split('\t')[16])
const o=[];for await(const l of rl.createInterface({input:process.stdin})){const c=l.split('\t');if(ids.has(c[1])&&!/^(link|wkdt|post|iata|icao|faac|unlc|tcid|phon|piny)$/.test(c[2])&&c[7]!='1')o.push([c[1],c[2],c[3]].join('\t'))}
fs.writeFileSync(process.argv[3],o.join('\n'));console.log('tagged names kept',o.length)
