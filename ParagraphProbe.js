import React,{useEffect,useState} from 'react';
import {AppRegistry,Text,View,ScrollView,StatusBar} from 'react-native';
const base={fontSize:20,fontWeight:'400',marginLeft:16,width:124,height:32,borderRadius:4,borderColor:'#C8C9CC',paddingHorizontal:12,paddingVertical:4};
const bg={backgroundColor:'#F5F6F7'};
const border={borderWidth:1};
const tag={...base,...bg,...border};
const label={color:'#42516D',fontSize:14,marginLeft:16,marginTop:18,marginBottom:6};
function Probe(){
 const [phase,set]=useState(0);
 useEffect(()=>{const a=setTimeout(()=>set(1),3000);const b=setTimeout(()=>set(2),6000);return()=>{clearTimeout(a);clearTimeout(b)}},[]);
 return <ScrollView style={{backgroundColor:'white'}} contentContainerStyle={{paddingTop:76,paddingBottom:50}}>
 <StatusBar hidden/>
 <Text style={{fontWeight:'700',fontSize:24,marginLeft:16}}>Fabric Text · {['Initial','Add border','Remove border'][phase]}</Text>
 <Text style={label}>1   Background + border · initial</Text>
 <Text style={tag}>预售</Text>
 <Text style={label}>2   Background only · control</Text>
 <Text style={{...base,...bg}}>停止营业</Text>
 <Text style={label}>3   Plain → background + border → plain</Text>
 <Text style={[base,phase===1?tag:null]}>预售</Text>
 <Text style={label}>4   Background → add border → remove border</Text>
 <Text style={[base,bg,phase===1?border:null]}>停止营业</Text>
 <Text style={label}>5   Nested and selectable</Text>
 <Text selectable style={{marginLeft:16,fontSize:19}}>Plain <Text style={{color:'#2766cc'}}>link</Text> · 中文 · العربية</Text>
 <Text style={label}>6   Inline attachment</Text>
 <Text style={{marginLeft:16,fontSize:19}}>Before <View style={{width:16,height:16,backgroundColor:'#2D9563'}}/> after</Text>
 </ScrollView>
}
AppRegistry.registerComponent('RNTesterApp',()=>Probe);
